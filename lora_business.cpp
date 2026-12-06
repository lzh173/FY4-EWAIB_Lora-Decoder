#include "lora_business.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <limits>
#include <sstream>
#include <unordered_set>

namespace lora {
namespace {
constexpr std::size_t kType1Size = 64;
constexpr std::size_t kType3Size = 10;
constexpr std::size_t kType2Header = 8;
constexpr std::size_t kMaxChunk = 247;
constexpr std::size_t kMaxFileSize = 512u * 1024u * 1024u;

std::uint16_t be16(const std::vector<std::uint8_t>& p, std::size_t i) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[i]) << 8) | p[i + 1]);
}
std::uint32_t be32(const std::vector<std::uint8_t>& p, std::size_t i) {
    return (static_cast<std::uint32_t>(p[i]) << 24) |
           (static_cast<std::uint32_t>(p[i + 1]) << 16) |
           (static_cast<std::uint32_t>(p[i + 2]) << 8) | p[i + 3];
}
std::uint32_t crc32_bytes(const std::uint8_t* bytes, std::size_t length) {
    std::uint32_t crc = 0xffffffffu;
    for (std::size_t i = 0; i < length; ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xffffffffu;
}
std::uint32_t ieee_crc32(const std::vector<std::uint8_t>& bytes) {
    return crc32_bytes(bytes.data(), bytes.size());
}
void append_be32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 24));
    out.push_back(static_cast<std::uint8_t>(value >> 16));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value));
}
std::uint32_t adler32_bytes(const std::vector<std::uint8_t>& bytes) {
    std::uint32_t a = 1, b = 0;
    for (const auto value : bytes) { a = (a + value) % 65521u; b = (b + a) % 65521u; }
    return (b << 16) | a;
}
void png_chunk(std::vector<std::uint8_t>& png, const char name[4], const std::vector<std::uint8_t>& data) {
    append_be32(png, static_cast<std::uint32_t>(data.size()));
    const auto start = png.size();
    png.insert(png.end(), name, name + 4);
    png.insert(png.end(), data.begin(), data.end());
    append_be32(png, crc32_bytes(png.data() + start, png.size() - start));
}
std::vector<std::uint8_t> encode_png(const GridPreview& preview) {
    if (!preview.width || !preview.height || preview.rgb.size() !=
        static_cast<std::size_t>(preview.width) * preview.height * 3) return {};
    std::vector<std::uint8_t> raw;
    raw.reserve((static_cast<std::size_t>(preview.width) * 3 + 1) * preview.height);
    for (std::size_t y = 0; y < preview.height; ++y) {
        raw.push_back(0);
        const auto first = y * preview.width * 3;
        raw.insert(raw.end(), preview.rgb.begin() + static_cast<std::ptrdiff_t>(first),
                   preview.rgb.begin() + static_cast<std::ptrdiff_t>(first + preview.width * 3));
    }
    std::vector<std::uint8_t> zlib{0x78, 0x01};
    for (std::size_t pos = 0; pos < raw.size();) {
        const auto take = static_cast<std::uint16_t>(std::min<std::size_t>(65535, raw.size() - pos));
        zlib.push_back(static_cast<std::uint8_t>(pos + take == raw.size()));
        zlib.push_back(static_cast<std::uint8_t>(take)); zlib.push_back(static_cast<std::uint8_t>(take >> 8));
        const auto inverted = static_cast<std::uint16_t>(~take);
        zlib.push_back(static_cast<std::uint8_t>(inverted)); zlib.push_back(static_cast<std::uint8_t>(inverted >> 8));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                    raw.begin() + static_cast<std::ptrdiff_t>(pos + take));
        pos += take;
    }
    append_be32(zlib, adler32_bytes(raw));
    std::vector<std::uint8_t> png{137,80,78,71,13,10,26,10};
    std::vector<std::uint8_t> ihdr;
    append_be32(ihdr, preview.width); append_be32(ihdr, preview.height);
    ihdr.insert(ihdr.end(), {8,2,0,0,0});
    png_chunk(png, "IHDR", ihdr); png_chunk(png, "IDAT", zlib); png_chunk(png, "IEND", {});
    return png;
}
std::optional<GridPreview> make_preview(const std::vector<std::uint8_t>& data, const ProductMetadata& metadata) {
    std::size_t header = 0; std::uint16_t width = 0, height = 0;
    if (metadata.product == "hmF2_GLB") { header = 18; width = 73; height = 71; }
    else if (metadata.product == "hmF2_CHN") { header = 18; width = 71; height = 61; }
    else if (metadata.product == "TEC_CHN") { header = 17; width = 71; height = 61; }
    else return std::nullopt;
    const auto pixels = static_cast<std::size_t>(width) * height;
    if (data.size() != header + pixels + 2 || data[data.size()-2] != '=' || data.back() != '=') return std::nullopt;
    const auto begin = data.begin() + static_cast<std::ptrdiff_t>(header);
    const auto bounds = std::minmax_element(begin, begin + static_cast<std::ptrdiff_t>(pixels));
    GridPreview preview; preview.width = width; preview.height = height;
    preview.minimum = *bounds.first; preview.maximum = *bounds.second; preview.rgb.resize(pixels * 3);
    const auto span = std::max<int>(1, preview.maximum - preview.minimum);
    for (std::size_t i = 0; i < pixels; ++i) {
        const float t = static_cast<float>(data[header + i] - preview.minimum) / span;
        const auto r = static_cast<std::uint8_t>(255.f * std::clamp(1.5f - std::abs(4.f*t - 3.f), 0.f, 1.f));
        const auto g = static_cast<std::uint8_t>(255.f * std::clamp(1.5f - std::abs(4.f*t - 2.f), 0.f, 1.f));
        const auto b = static_cast<std::uint8_t>(255.f * std::clamp(1.5f - std::abs(4.f*t - 1.f), 0.f, 1.f));
        preview.rgb[i*3] = r; preview.rgb[i*3+1] = g; preview.rgb[i*3+2] = b;
    }
    return preview;
}
bool sensible_bcd(const std::vector<std::uint8_t>& data, ProductMetadata& out) {
    if (data.size() < 10) return false;
    const auto marker = std::search(data.begin(), data.begin() + std::min<std::size_t>(16, data.size()),
                                    "NCSW", "NCSW" + 4);
    if (marker == data.begin() + std::min<std::size_t>(16, data.size())) return false;
    const std::size_t marker_pos = static_cast<std::size_t>(marker - data.begin());
    if (marker_pos == 0 || marker_pos + 4 > data.size()) return false;
    const std::size_t timestamp_pos = marker_pos + 4;
    std::size_t timestamp_size = 0;
    if (data.size() >= timestamp_pos + 6) {
        bool valid6 = true;
        for (std::size_t i = timestamp_pos; i < timestamp_pos + 6; ++i)
            valid6 = valid6 && (data[i] >> 4) <= 9 && (data[i] & 0x0f) <= 9;
        if (valid6) timestamp_size = 6;
    }
    if (!timestamp_size && data.size() >= timestamp_pos + 5) {
        bool valid5 = true;
        for (std::size_t i = timestamp_pos; i < timestamp_pos + 5; ++i)
            valid5 = valid5 && (data[i] >> 4) <= 9 && (data[i] & 0x0f) <= 9;
        if (valid5) timestamp_size = 5;
    }
    if (!timestamp_size) return false;
    for (std::size_t i = timestamp_pos; i < timestamp_pos + timestamp_size; ++i) {
        if ((data[i] >> 4) > 9 || (data[i] & 0x0f) > 9) return false;
    }
    std::string digits;
    for (std::size_t i = timestamp_pos; i < timestamp_pos + timestamp_size; ++i) {
        digits.push_back(static_cast<char>('0' + (data[i] >> 4)));
        digits.push_back(static_cast<char>('0' + (data[i] & 0x0f)));
    }
    out.product.assign(data.begin(), data.begin() + marker_pos);
    out.source.assign(data.begin() + marker_pos, data.begin() + marker_pos + 4);
    out.timestamp_bcd = std::move(digits);
    return true;
}
} // namespace

Assembler::Assembler() = default;
Assembler::~Assembler() = default;

struct Assembler::Assembly {
    std::uint8_t frame_id = 0;
    bool has_name = false;
    std::string name;
    std::uint32_t length = 0;
    std::uint32_t file_id = 0;
    bool has_end = false;
    std::uint16_t count = 0;
    double first_time = 0.0;
    double last_time = 0.0;
    bool has_time = false;
    bool has_data = false;
    bool invalid = false;
    std::string invalid_reason;
    std::vector<std::optional<std::vector<std::uint8_t>>> chunks;
};

void Assembler::add_diagnostic_locked(const std::string& note) {
    diagnostics_.push_back(note);
    constexpr std::size_t max_diagnostics = 2048;
    if (diagnostics_.size() > max_diagnostics) diagnostics_.erase(diagnostics_.begin());
}

void Assembler::ingest(const std::vector<std::uint8_t>& payload, double time) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool prefixed = payload.size() >= 4 && payload[1] == 'S' && payload[2] == 'W';
    if (prefixed && payload[3] == 2) {
        if (pending_prefixed_packet_) {
            auto completed = *pending_prefixed_packet_;
            completed.push_back(payload.front());
            ingest_locked(completed, pending_prefixed_time_, false);
        }
        pending_prefixed_packet_ = std::vector<std::uint8_t>(payload.begin() + 1, payload.end());
        pending_prefixed_time_ = time;
        return;
    }
    if (pending_prefixed_packet_) {
        auto completed = *pending_prefixed_packet_;
        if (prefixed) completed.push_back(payload.front());
        ingest_locked(completed, pending_prefixed_time_, false);
        pending_prefixed_packet_.reset();
    }
    if (prefixed) {
        ingest_locked(std::vector<std::uint8_t>(payload.begin() + 1, payload.end()), time, true);
    } else {
        ingest_locked(payload, time, false);
    }
}

void Assembler::ingest_locked(const std::vector<std::uint8_t>& payload, double time, bool prefixed) {
    const auto& p = payload;
    if (p.size() < 3 || p[0] != 'S' || p[1] != 'W') {
        add_diagnostic_locked("Ignored packet: missing SW header");
        return;
    }
    const auto type = p[2];
    if ((type == 1 && p.size() != kType1Size - (prefixed ? 1u : 0u)) ||
        (type == 3 && p.size() != kType3Size - (prefixed ? 1u : 0u)) ||
        (type != 1 && type != 2 && type != 3)) {
        add_diagnostic_locked("Ignored packet: unsupported type or invalid fixed packet size");
        return;
    }
    if (type == 2 && p.size() < kType2Header) {
        add_diagnostic_locked("Ignored packet: short type 2 header");
        return;
    }
    const auto frame = p[3];
    auto it = std::find_if(assemblies_.begin(), assemblies_.end(),
                           [frame](const Assembly& a) { return a.frame_id == frame; });
    if (it != assemblies_.end() && ((type == 1 && it->has_name && it->has_end) ||
                                    (type == 1 && it->has_name && it->has_data && time > it->last_time + 1.0))) {
        assemblies_.erase(it);
        it = assemblies_.end();
    }
    if (it == assemblies_.end()) {
        assemblies_.push_back(Assembly{});
        it = std::prev(assemblies_.end());
        it->frame_id = frame;
    }
    auto& a = *it;
    if (!a.has_time) { a.first_time = time; a.has_time = true; }
    a.last_time = time;

    if (type == 1) {
        const std::size_t name_len = p[4];
        if (name_len == 0 || 5 + name_len + 10 > p.size()) {
            add_diagnostic_locked("Ignored type 1 packet: invalid name length");
            return;
        }
        const auto declared_length = be32(p, 5 + name_len);
        const auto file_id = be32(p, 9 + name_len);
        const auto count = be16(p, 13 + name_len);
        if (count == 0 || declared_length > kMaxFileSize || declared_length == 0) {
            add_diagnostic_locked("Invalid assembly metadata: zero segment count/length or excessive file length");
            a.invalid = true; a.invalid_reason = "invalid metadata"; return;
        }
        const std::string name(p.begin() + 5, p.begin() + 5 + name_len);
        if (a.has_name && (a.name != name || a.length != declared_length || a.file_id != file_id || a.count != count)) {
            a.invalid = true; a.invalid_reason = "conflicting metadata";
            add_diagnostic_locked("Assembly invalidated: conflicting type 1 metadata");
            return;
        }
        if (a.has_end && (a.file_id != file_id || a.count != count)) {
            a.invalid = true; a.invalid_reason = "metadata/end mismatch";
            add_diagnostic_locked("Assembly invalidated: type 1 metadata does not match type 3 end");
            return;
        }
        a.has_name = true; a.name = name; a.length = declared_length; a.file_id = file_id; a.count = count;
        if (a.chunks.size() > count) {
            a.invalid = true; a.invalid_reason = "segment index exceeds declared count";
            add_diagnostic_locked("Assembly invalidated: previously received segment index exceeds declared count");
        } else a.chunks.resize(count);
    } else if (type == 3) {
        const auto count = be16(p, 4);
        const auto end_id = prefixed ?
            ((static_cast<std::uint32_t>(p[6]) << 16) | (static_cast<std::uint32_t>(p[7]) << 8) | p[8]) :
            be32(p, 6);
        if (count == 0) { add_diagnostic_locked("Ignored type 3 packet: zero segment count"); return; }
        const auto end_matches = [&](std::uint32_t id) {
            return prefixed ? ((id >> 8) == end_id) : (id == end_id);
        };
        if (a.has_end && (a.count != count || !end_matches(a.file_id))) {
            a.invalid = true; a.invalid_reason = "conflicting end packets";
            add_diagnostic_locked("Assembly invalidated: conflicting type 3 end packets");
            return;
        }
        if (a.has_name && (a.count != count || !end_matches(a.file_id))) {
            a.invalid = true; a.invalid_reason = "metadata/end mismatch";
            add_diagnostic_locked("Assembly invalidated: type 3 end does not match metadata");
            return;
        }
        a.has_end = true; a.count = count;
        if (!a.has_name) a.file_id = prefixed ? (end_id << 8) : end_id;
        if (a.chunks.size() > count) {
            a.invalid = true; a.invalid_reason = "segment index exceeds end count";
            add_diagnostic_locked("Assembly invalidated: previously received segment index exceeds type 3 count");
        } else a.chunks.resize(count);
    } else {
        const auto index = be16(p, 4);
        const auto size = be16(p, 6);
        const auto expected_size = kType2Header + size;
        const auto has_short_capture_tail = prefixed && p.size() + 1 == expected_size;
        if (size == 0 || size > kMaxChunk ||
            (p.size() != expected_size && !has_short_capture_tail)) {
            add_diagnostic_locked("Ignored type 2 packet: invalid chunk length"); return;
        }
        if ((a.has_name || a.has_end) && index >= a.count) {
            a.invalid = true; a.invalid_reason = "segment index exceeds declared count";
            add_diagnostic_locked("Assembly invalidated: segment index is outside declared count"); return;
        }
        if (index >= 65535) { add_diagnostic_locked("Ignored type 2 packet: unsupported segment index"); return; }
        if (a.chunks.size() <= index) a.chunks.resize(static_cast<std::size_t>(index) + 1);
        std::vector<std::uint8_t> chunk(p.begin() + kType2Header, p.end());
        if (a.chunks[index]) {
            if (*a.chunks[index] != chunk) {
                a.invalid = true; a.invalid_reason = "conflicting duplicate segment";
                add_diagnostic_locked("Assembly invalidated: duplicate segment contains different bytes"); return;
            }
        } else { a.chunks[index] = std::move(chunk); a.has_data = true; }
    }
    if (a.has_name && a.has_end && !a.invalid && a.chunks.size() == a.count &&
        std::all_of(a.chunks.begin(), a.chunks.end(), [](const auto& c) { return c.has_value(); })) {
        complete_locked(static_cast<std::size_t>(std::distance(assemblies_.begin(), it)), time);
    }
}

void Assembler::complete_locked(std::size_t index, double time) {
    auto& a = assemblies_[index];
    std::vector<std::uint8_t> data;
    std::size_t total = 0;
    for (const auto& c : a.chunks) total += c->size();
    if (total < a.length) {
        add_diagnostic_locked("Incomplete data: segment bytes shorter than declared length");
        a.invalid = true; a.invalid_reason = "short data"; return;
    }
    data.reserve(a.length);
    for (const auto& c : a.chunks) {
        const auto remaining = static_cast<std::size_t>(a.length) - data.size();
        const auto take = std::min(remaining, c->size());
        data.insert(data.end(), c->begin(), c->begin() + take);
        if (data.size() == a.length) break;
    }
    const auto crc = ieee_crc32(data);
    if (crc != a.file_id) {
        std::ostringstream message;
        message << "CRC-32 mismatch for '" << a.name << "' (declared id " << a.file_id << ", calculated " << crc << ')';
        add_diagnostic_locked(message.str());
        a.invalid = true; a.invalid_reason = "CRC-32 mismatch"; return;
    }
    auto duplicate = std::find_if(files_.begin(), files_.end(), [&](const CompletedFile& f) {
        return f.id == a.file_id && f.data.size() == data.size() && f.name == a.name && f.data == data;
    });
    if (duplicate != files_.end()) {
        ++duplicate->receptions;
        duplicate->last_time = time;
        if (!output_directory_.empty()) { const auto raw_path = write_file_locked(*duplicate); write_preview_locked(*duplicate, raw_path); }
    } else {
        CompletedFile file;
        file.name = a.name; file.data = std::move(data); file.id = a.file_id;
        file.first_time = a.first_time; file.last_time = time; file.segment_count = a.count;
        file.receptions = 1; file.integrity = true; file.crc_valid = true; file.status = "crc_valid";
        ProductMetadata metadata;
        if (sensible_bcd(file.data, metadata)) {
            file.product = metadata;
            file.preview = make_preview(file.data, metadata);
        }
        files_.push_back(std::move(file));
        if (!output_directory_.empty()) { const auto raw_path = write_file_locked(files_.back()); write_preview_locked(files_.back(), raw_path); }
    }
    assemblies_.erase(assemblies_.begin() + static_cast<std::ptrdiff_t>(index));
}

void Assembler::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    assemblies_.clear(); files_.clear(); diagnostics_.clear();
    pending_prefixed_packet_.reset(); pending_prefixed_time_ = 0.0;
}
std::vector<CompletedFile> Assembler::files() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return files_;
}
std::vector<std::string> Assembler::diagnostics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return diagnostics_;
}
void Assembler::clear_diagnostics() {
    std::lock_guard<std::mutex> lock(mutex_);
    diagnostics_.clear();
}
std::filesystem::path Assembler::output_directory() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return output_directory_;
}
std::string Assembler::sanitize_filename(const std::string& name) {
    std::string result;
    result.reserve(name.size());
    for (const unsigned char ch : name) {
        if (ch < 32 || ch == 127 || ch == '/' || ch == '\\' || ch == ':' || ch == '*' ||
            ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') result.push_back('_');
        else result.push_back(static_cast<char>(ch));
    }
    while (!result.empty() && (result.back() == '.' || result.back() == ' ')) result.pop_back();
    while (!result.empty() && (result.front() == '.' || result.front() == ' ')) result.erase(result.begin());
    if (result.empty() || result == "." || result == "..") result = "unnamed";
    return result;
}
void Assembler::set_output_directory(const std::filesystem::path& directory) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (directory.empty()) { output_directory_.clear(); return; }
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) { add_diagnostic_locked("Unable to create output directory: " + ec.message()); return; }
    if (!std::filesystem::is_directory(directory, ec) || ec) {
        add_diagnostic_locked("Output path is not a usable directory");
        return;
    }
    output_directory_ = directory;
    for (const auto& file : files_) { const auto raw_path = write_file_locked(file); write_preview_locked(file, raw_path); }
}
void Assembler::write_preview_locked(const CompletedFile& file, const std::filesystem::path& raw_path) {
    if (!file.preview || raw_path.empty()) return;
    const auto png = encode_png(*file.preview);
    if (png.empty()) return;
    auto path = raw_path; path.replace_extension(".png");
    const auto matches = [&](const std::filesystem::path& candidate) {
        std::ifstream existing(candidate, std::ios::binary);
        if (!existing) return false;
        return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(existing)), {}) == png;
    };
    std::error_code ec;
    if (std::filesystem::exists(path, ec) && !ec && !matches(path)) {
        const auto stem = path.stem().string(); unsigned suffix = 1;
        do { path = path.parent_path() / (stem + "_" + std::to_string(suffix++) + ".png"); }
        while (std::filesystem::exists(path, ec) && !ec && !matches(path));
    }
    if (std::filesystem::exists(path, ec) && !ec && matches(path)) return;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) { add_diagnostic_locked("Unable to write preview: " + path.string()); return; }
    out.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    if (!out) add_diagnostic_locked("Failed while writing preview: " + path.string());
}
std::filesystem::path Assembler::write_file_locked(const CompletedFile& file) {
    std::error_code ec;
    std::filesystem::create_directories(output_directory_, ec);
    if (ec) { add_diagnostic_locked("Unable to create output directory: " + ec.message()); return {}; }
    const auto base = sanitize_filename(file.name);
    const auto original = output_directory_ / base;
    auto path = original;
    const auto matches_contents = [&](const std::filesystem::path& candidate) {
        std::ifstream existing(candidate, std::ios::binary);
        if (!existing) return false;
        std::vector<std::uint8_t> contents((std::istreambuf_iterator<char>(existing)),
                                          std::istreambuf_iterator<char>());
        return contents == file.data;
    };
    if (std::filesystem::exists(path, ec) && !ec && !matches_contents(path)) {
        const auto ext = original.extension();
        const auto stem = original.stem().string();
        const auto tagged = stem + "_" + std::to_string(file.id);
        path = output_directory_ / (tagged + ext.string());
        unsigned suffix = 1;
        while (std::filesystem::exists(path, ec) && !ec && !matches_contents(path)) {
            path = output_directory_ / (tagged + "_" + std::to_string(suffix++) + ext.string());
        }
    }
    if (std::filesystem::exists(path, ec) && !ec && matches_contents(path)) return path;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) { add_diagnostic_locked("Unable to write output file: " + path.string()); return {}; }
    if (!file.data.empty()) out.write(reinterpret_cast<const char*>(file.data.data()), static_cast<std::streamsize>(file.data.size()));
    if (!out) { add_diagnostic_locked("Failed while writing output file: " + path.string()); return {}; }
    return path;
}

} // namespace lora
