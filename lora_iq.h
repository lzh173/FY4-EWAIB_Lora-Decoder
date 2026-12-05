#pragma once

#include <complex>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace lora::iq {

enum class Format { Auto, CS8, ZIQ, Wav16 };

struct Metadata {
    Format format = Format::Auto;
    std::uint64_t sample_rate = 0;
    // Zero when the number of complex samples is not known (compressed ZIQ).
    std::uint64_t total_samples = 0;
    bool compressed = false;
    std::uint8_t bits_per_component = 0;
    std::string annotation;
};

struct Block {
    std::uint64_t first_sample = 0;
    std::vector<std::complex<float>> samples;
};

class Reader {
public:
    Reader();
    ~Reader();
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    Reader(Reader&&) noexcept;
    Reader& operator=(Reader&&) noexcept;

    // Auto detects ZIQ/WAV signatures; otherwise uses CS8. CS8 requires a sample-rate override.
    // For container formats the override is ignored. On failure, error describes the problem.
    bool open(const std::string& path, Format format, std::uint64_t cs8_sample_rate,
              std::string& error);
    // Returns true with an empty block only at clean EOF; false on a malformed/truncated stream.
    // A successful nonempty block always contains at most max_samples complex IQ pairs.
    bool read(Block& block, std::size_t max_samples, std::string& error);
    const Metadata& metadata() const noexcept { return metadata_; }
    void close() noexcept;

private:
    struct Decompressor;
    std::ifstream file_;
    Metadata metadata_;
    std::unique_ptr<Decompressor> decompressor_;
    std::uint64_t sample_index_ = 0;
    std::uint64_t data_remaining_ = 0;
    std::size_t buffered_bytes_ = 0;
    std::uint8_t partial_[4]{};
    bool bounded_ = false;
    bool opened_ = false;
    bool eof_ = false;

    bool read_bytes(std::uint8_t* output, std::size_t count, std::size_t& got,
                    std::string& error);
};

} // namespace lora::iq
