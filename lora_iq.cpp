#include "lora_iq.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <limits>
#include <utility>

#include <zstd.h>

namespace lora::iq {
namespace {

std::uint16_t le16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (std::uint16_t(p[1]) << 8));
}
std::uint32_t le32(const std::uint8_t* p) {
    return std::uint32_t(le16(p)) | (std::uint32_t(le16(p + 2)) << 16);
}
std::uint64_t le64(const std::uint8_t* p) {
    return std::uint64_t(le32(p)) | (std::uint64_t(le32(p + 4)) << 32);
}
bool matches(const std::uint8_t* p, const char* signature, std::size_t length) {
    return std::memcmp(p, signature, length) == 0;
}
bool exact(std::ifstream& file, std::uint8_t* dest, std::size_t length) {
    return static_cast<bool>(file.read(reinterpret_cast<char*>(dest),
                                       static_cast<std::streamsize>(length)));
}

} // namespace

struct Reader::Decompressor {
    ZSTD_DStream* stream = ZSTD_createDStream();
    std::array<std::uint8_t, 65536> input{};
    std::size_t size = 0;
    std::size_t pos = 0;
    bool input_eof = false;
    bool frame_complete = false;
    ~Decompressor() { ZSTD_freeDStream(stream); }
};

Reader::Reader() = default;
Reader::~Reader() { close(); }
Reader::Reader(Reader&&) noexcept = default;
Reader& Reader::operator=(Reader&&) noexcept = default;

void Reader::close() noexcept {
    decompressor_.reset();
    file_.close();
    file_.clear();
    metadata_ = {};
    sample_index_ = data_remaining_ = 0;
    buffered_bytes_ = 0;
    bounded_ = opened_ = eof_ = false;
}

bool Reader::open(const std::string& path, Format format, std::uint64_t cs8_sample_rate,
                  std::string& error) {
    close();
    error.clear();
    file_.open(std::filesystem::u8path(path), std::ios::binary | std::ios::ate);
    if (!file_) { error = "Cannot open IQ file"; return false; }
    const auto end = file_.tellg();
    if (end < 0) { error = "Cannot determine IQ file size"; close(); return false; }
    const auto size = static_cast<std::uint64_t>(end);
    file_.seekg(0);
    std::uint8_t prefix[12]{};
    if (size >= 4 && !exact(file_, prefix, static_cast<std::size_t>(std::min<std::uint64_t>(size, 12)))) {
        error = "Cannot inspect IQ file"; close(); return false;
    }
    file_.clear();
    file_.seekg(0);
    if (format == Format::Auto) {
        format = size >= 4 && matches(prefix, "ZIQ_", 4) ? Format::ZIQ :
                 size >= 4 && matches(prefix, "RIFF", 4) ? Format::Wav16 : Format::CS8;
    }
    metadata_.format = format;
    std::uint64_t payload_offset = 0;
    if (format == Format::CS8) {
        if (!cs8_sample_rate) error = "CS8 requires a nonzero sample rate override";
        else if (size % 2) error = "CS8 contains an incomplete IQ sample";
        else {
            metadata_.sample_rate = cs8_sample_rate;
            metadata_.bits_per_component = 8;
            metadata_.total_samples = size / 2;
            data_remaining_ = size;
            bounded_ = true;
        }
    } else if (format == Format::ZIQ) {
        std::uint8_t header[22];
        if (size < sizeof(header) || !exact(file_, header, sizeof(header)) ||
            !matches(header, "ZIQ_", 4)) error = "Invalid ZIQ header";
        else if (header[4] > 1 || (header[5] != 8 && header[5] != 16) || !le64(header + 6))
            error = "Unsupported ZIQ compression, bit depth, or sample rate";
        else {
            const auto annotation_length = le64(header + 14);
            if (annotation_length > size - sizeof(header) || annotation_length > 16 * 1024 * 1024)
                error = "Invalid or oversized ZIQ annotation";
            else {
                metadata_.compressed = header[4] == 1;
                metadata_.bits_per_component = header[5];
                metadata_.sample_rate = le64(header + 6);
                metadata_.annotation.resize(static_cast<std::size_t>(annotation_length));
                if (annotation_length && !file_.read(metadata_.annotation.data(),
                    static_cast<std::streamsize>(annotation_length))) error = "Truncated ZIQ annotation";
                payload_offset = sizeof(header) + annotation_length;
                const auto bytes = size - payload_offset;
                if (error.empty() && !metadata_.compressed) {
                    const std::uint64_t stride = header[5] / 4;
                    if (bytes % stride) error = "ZIQ contains an incomplete IQ sample";
                    else {
                        metadata_.total_samples = bytes / stride;
                        data_remaining_ = bytes;
                        bounded_ = true;
                    }
                } else if (error.empty()) {
                    if (!bytes) error = "Empty compressed ZIQ stream";
                    else {
                        decompressor_ = std::make_unique<Decompressor>();
                        if (!decompressor_->stream || ZSTD_isError(ZSTD_initDStream(decompressor_->stream)))
                            error = "Cannot initialize zstd decoder";
                    }
                }
            }
        }
    } else if (format == Format::Wav16) {
        std::uint8_t riff[12];
        if (size < 12 || !exact(file_, riff, 12) || !matches(riff, "RIFF", 4) ||
            !matches(riff + 8, "WAVE", 4)) error = "Invalid RIFF/WAVE header";
        else if (std::uint64_t(le32(riff + 4)) + 8 != size)
            error = "Invalid RIFF size (RF64 is unsupported)";
        else {
            bool have_fmt = false, have_data = false;
            std::uint64_t cursor = 12;
            while (cursor + 8 <= size && !have_data && error.empty()) {
                std::uint8_t chunk[8];
                if (!exact(file_, chunk, 8)) { error = "Truncated WAV chunk header"; break; }
                cursor += 8;
                const std::uint64_t length = le32(chunk + 4);
                if (length > size - cursor || (length & 1 && length == size - cursor)) {
                    error = "WAV chunk exceeds file bounds"; break;
                }
                if (matches(chunk, "fmt ", 4)) {
                    std::uint8_t fmt[16];
                    if (have_fmt || length < 16 || !exact(file_, fmt, 16)) {
                        error = "Invalid WAV fmt chunk"; break;
                    }
                    if (le16(fmt) != 1 || le16(fmt + 2) != 2 || !le32(fmt + 4) ||
                        le16(fmt + 12) != 4 || le16(fmt + 14) != 16 ||
                        std::uint64_t(le32(fmt + 4)) * 4 != le32(fmt + 8)) {
                        error = "WAV must be stereo 16-bit PCM IQ"; break;
                    }
                    metadata_.sample_rate = le32(fmt + 4);
                    metadata_.bits_per_component = 16;
                    have_fmt = true;
                } else if (matches(chunk, "data", 4)) {
                    if (!have_fmt || length % 4) { error = "Missing WAV format or incomplete IQ sample"; break; }
                    have_data = true;
                    metadata_.total_samples = length / 4;
                    data_remaining_ = length;
                    bounded_ = true;
                    payload_offset = cursor;
                    break;
                }
                cursor += length + (length & 1);
                file_.seekg(static_cast<std::streamoff>(cursor));
                if (!file_) { error = "Cannot seek WAV chunk"; break; }
            }
            if (error.empty() && !have_data) error = "Missing WAV data chunk";
        }
    } else error = "Unsupported IQ format";
    if (!error.empty()) { close(); return false; }
    if (format == Format::Wav16 || format == Format::ZIQ) file_.seekg(static_cast<std::streamoff>(payload_offset));
    if (!file_) { error = "Cannot seek IQ payload"; close(); return false; }
    opened_ = true;
    return true;
}

bool Reader::read_bytes(std::uint8_t* output, std::size_t count, std::size_t& got,
                        std::string& error) {
    got = 0;
    if (!decompressor_) {
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(count, data_remaining_));
        if (!n) return true;
        file_.read(reinterpret_cast<char*>(output), static_cast<std::streamsize>(n));
        got = static_cast<std::size_t>(file_.gcount());
        data_remaining_ -= got;
        if (got != n) { error = "Truncated IQ payload"; return false; }
        return true;
    }
    auto& d = *decompressor_;
    while (got < count) {
        if (d.pos == d.size && !d.input_eof) {
            file_.read(reinterpret_cast<char*>(d.input.data()),
                       static_cast<std::streamsize>(d.input.size()));
            d.size = static_cast<std::size_t>(file_.gcount());
            d.pos = 0;
            if (!d.size) {
                if (file_.bad()) { error = "Cannot read compressed ZIQ payload"; return false; }
                d.input_eof = true;
            }
        }
        if (d.pos == d.size && d.input_eof) {
            if (!d.frame_complete) { error = "Truncated zstd frame"; return false; }
            return true;
        }
        ZSTD_inBuffer input{d.input.data(), d.size, d.pos};
        ZSTD_outBuffer out{output + got, count - got, 0};
        const auto remaining = ZSTD_decompressStream(d.stream, &out, &input);
        if (ZSTD_isError(remaining)) {
            error = std::string("Invalid zstd stream: ") + ZSTD_getErrorName(remaining);
            return false;
        }
        d.pos = input.pos;
        got += out.pos;
        d.frame_complete = remaining == 0;
        if (!out.pos && input.pos == input.size && d.input_eof && !d.frame_complete) {
            error = "Truncated zstd frame"; return false;
        }
        if (!out.pos && input.pos == 0 && d.input_eof) {
            error = "Stalled zstd decoder"; return false;
        }
    }
    return true;
}

bool Reader::read(Block& block, std::size_t max_samples, std::string& error) {
    block.samples.clear();
    block.first_sample = sample_index_;
    error.clear();
    if (!opened_) { error = "IQ reader is not open"; return false; }
    if (!max_samples || max_samples > std::numeric_limits<std::size_t>::max() / 4) {
        error = "Invalid IQ block size"; return false;
    }
    const std::size_t stride = metadata_.bits_per_component / 4;
    if (sample_index_ > std::numeric_limits<std::uint64_t>::max() - max_samples) {
        error = "Sample index overflow"; return false;
    }
    if (eof_) return true;
    std::vector<std::uint8_t> bytes(max_samples * stride);
    std::copy_n(partial_, buffered_bytes_, bytes.data());
    std::size_t filled = buffered_bytes_;
    while (filled < bytes.size()) {
        std::size_t got = 0;
        if (!read_bytes(bytes.data() + filled, bytes.size() - filled, got, error)) return false;
        filled += got;
        if (!got) { eof_ = true; break; }
    }
    if (eof_ && filled % stride) { error = "IQ payload ends mid-sample"; return false; }
    const auto samples = filled / stride;
    buffered_bytes_ = filled % stride;
    std::copy_n(bytes.data() + samples * stride, buffered_bytes_, partial_);
    block.samples.reserve(samples);
    for (std::size_t i = 0; i < samples; ++i) {
        const auto* p = bytes.data() + i * stride;
        if (stride == 2) {
            block.samples.emplace_back(static_cast<float>(static_cast<std::int8_t>(p[0])) / 128.f,
                                       static_cast<float>(static_cast<std::int8_t>(p[1])) / 128.f);
        } else {
            block.samples.emplace_back(static_cast<float>(static_cast<std::int16_t>(le16(p))) / 32768.f,
                                       static_cast<float>(static_cast<std::int16_t>(le16(p + 2))) / 32768.f);
        }
    }
    sample_index_ += samples;
    return true;
}

} // namespace lora::iq
