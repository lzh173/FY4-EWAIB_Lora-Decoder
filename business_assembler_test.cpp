#include "lora_business.h"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {
std::uint32_t crc32(const std::vector<std::uint8_t>& bytes) {
    std::uint32_t crc = 0xffffffffu;
    for (const auto byte : bytes) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xffffffffu;
}
void be16(std::vector<std::uint8_t>& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value));
}
void be32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 24));
    out.push_back(static_cast<std::uint8_t>(value >> 16));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value));
}
std::vector<std::uint8_t> metadata(std::uint8_t frame, const std::string& name,
                                   const std::vector<std::uint8_t>& data) {
    std::vector<std::uint8_t> out{'S', 'W', 1, frame, static_cast<std::uint8_t>(name.size())};
    out.insert(out.end(), name.begin(), name.end());
    be32(out, static_cast<std::uint32_t>(data.size()));
    be32(out, crc32(data));
    be16(out, 1);
    out.resize(64);
    return out;
}
std::vector<std::uint8_t> chunk(std::uint8_t frame, const std::vector<std::uint8_t>& data) {
    std::vector<std::uint8_t> out{'S', 'W', 2, frame};
    be16(out, 0); be16(out, static_cast<std::uint16_t>(data.size()));
    out.insert(out.end(), data.begin(), data.end());
    return out;
}
std::vector<std::uint8_t> end(std::uint8_t frame, const std::vector<std::uint8_t>& data) {
    std::vector<std::uint8_t> out{'S', 'W', 3, frame};
    be16(out, 1); be32(out, crc32(data));
    return out;
}
bool check_standard() {
    const std::vector<std::uint8_t> data{'s','t','a','n','d','a','r','d'};
    lora::Assembler assembler;
    assembler.ingest(metadata(1, "standard.bin", data), 0.0);
    assembler.ingest(chunk(1, data), 0.1);
    assembler.ingest(end(1, data), 0.2);
    const auto files = assembler.files();
    return files.size() == 1 && files[0].data == data && files[0].crc_valid;
}
bool check_ziq_prefix() {
    std::vector<std::uint8_t> data(247);
    for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(i * 17 + 3);
    const auto type1 = metadata(2, "ziq.bin", data);
    const auto type2 = chunk(2, data);
    const auto type3 = end(2, data);
    std::vector<std::uint8_t> p1{0}; p1.insert(p1.end(), type1.begin(), type1.end() - 1);
    std::vector<std::uint8_t> p2{0}; p2.insert(p2.end(), type2.begin(), type2.end() - 1);
    std::vector<std::uint8_t> p3{type2.back()}; p3.insert(p3.end(), type3.begin(), type3.end() - 1);
    lora::Assembler assembler;
    assembler.ingest(p1, 0.0);
    assembler.ingest(p2, 0.1);
    assembler.ingest(p3, 0.2);
    const auto files = assembler.files();
    return files.size() == 1 && files[0].data == data && files[0].crc_valid;
}
} // namespace

int main() {
    const bool standard = check_standard();
    const bool ziq = check_ziq_prefix();
    if (!standard || !ziq) {
        std::cerr << "business assembler regression failed: standard=" << standard
                  << " ziq=" << ziq << '\n';
        return 1;
    }
    return 0;
}
