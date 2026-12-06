#pragma once

#include <complex>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lora {
enum class IqMode { Normal, Inverted, Both };
enum class LdroMode { Auto, Enabled, Disabled, Both };

struct Config {
    int sf = 9;                         // Supported: SF7..SF12.
    double bandwidth_hz = 812500.0;
    IqMode iq_mode = IqMode::Both;
    LdroMode ldro_mode = LdroMode::Both;
    double cfo_hz = 0.0;               // Known frequency correction, Hz.
    double timing_search_symbols = 2.0;
};
struct Candidate {
    std::size_t sample_offset = 0;     // Approximate preamble start in this block.
    int run_symbols = 0;
    bool inverted = false;
    int peak_bin = 0;
    float sharpness = 0;
};
struct Packet {
    std::vector<std::uint8_t> payload; // Explicit-header length, including 2 payload CRC data bytes.
    std::size_t sample_offset = 0;     // Relative to supplied IQ window.
    double timing_offset_symbols = 0;
    double header_offset_symbols = 0;
    double cfo_hz = 0;
    int preamble_bin = 0;
    int coding_rate = 0;               // 1..4 denotes 4/5..4/8.
    std::uint16_t payload_crc = 0;
    double snr_db = 0.0;                  // Preamble peak-to-noise estimate.
    bool inverted = false;
    bool ldro = false;
};

// Candidate offsets are relative to this block. Stream callers should retain
// enough overlap for complete packets and deduplicate candidates at boundaries.
std::vector<Candidate> detect_candidates(const std::vector<std::complex<float>>& iq,
                                         double sample_rate, const Config& config = {},
                                          std::size_t scan_samples = 0);
// With candidate nonnull, search just that candidate; otherwise scan the window.
// Only explicit-header, payload-CRC-validated packets are returned.
std::vector<Packet> decode_window(const std::vector<std::complex<float>>& iq,
                                  double sample_rate, const Config& config = {},
                                  const Candidate* candidate = nullptr);
} // namespace lora
