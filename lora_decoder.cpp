#include "lora_decoder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#ifdef LORA_HAS_FFTW
#include <fftw3.h>
#endif

namespace lora {
namespace {
constexpr double pi = 3.14159265358979323846;
using cf = std::complex<float>;

void validate(double fs, const Config& cfg) {
    if (cfg.sf < 7 || cfg.sf > 12 || !std::isfinite(fs) || !std::isfinite(cfg.bandwidth_hz) ||
        !std::isfinite(cfg.cfo_hz) || !std::isfinite(cfg.timing_search_symbols) ||
        fs < cfg.bandwidth_hz || cfg.bandwidth_hz <= 0 || cfg.timing_search_symbols < 0 ||
        cfg.timing_search_symbols > 8)
        throw std::invalid_argument("LoRa requires SF7..12, fs >= BW, and finite configuration");
}

int wrap(int x, int mod) { x %= mod; return x < 0 ? x + mod : x; }

#ifdef LORA_HAS_FFTW
// FFTW's planner state is global. Plan creation and destruction must not overlap.
std::mutex& fftw_planner_mutex() {
    static auto* mutex = new std::mutex;
    return *mutex;
}
#endif
// Reuse FFTW plans per worker thread; fallback keeps offline/minimal builds working.
void fft(std::vector<cf>& a) {
#ifdef LORA_HAS_FFTW
    struct Plan {
        int size;
        fftwf_plan handle;
        explicit Plan(int n) : size(n), handle(nullptr) {
            auto* buffer=static_cast<fftwf_complex*>(fftwf_malloc(sizeof(fftwf_complex)*n));
            if(buffer) {
                handle=fftwf_plan_dft_1d(n,buffer,buffer,FFTW_FORWARD,FFTW_ESTIMATE|FFTW_UNALIGNED);
                fftwf_free(buffer);
            }
        }
        ~Plan() {
            if (handle) {
                std::lock_guard<std::mutex> guard(fftw_planner_mutex());
                fftwf_destroy_plan(handle);
            }
        }
    };
    thread_local std::vector<std::unique_ptr<Plan>> plans;
    const auto size=static_cast<int>(a.size());
    auto plan=std::find_if(plans.begin(),plans.end(),[&](const auto& entry){return entry->size==size;});
    if(plan==plans.end()) {
        // Execution is thread-safe for independent plans; planning is serialized.
        std::lock_guard<std::mutex> guard(fftw_planner_mutex());
        plans.push_back(std::make_unique<Plan>(size));
        plan=std::prev(plans.end());
    }
    if((*plan)->handle) {
        fftwf_execute_dft((*plan)->handle,reinterpret_cast<fftwf_complex*>(a.data()),
                          reinterpret_cast<fftwf_complex*>(a.data()));
        return;
    }
#endif
    static const std::array<cf, 17> steps = [] {
        std::array<cf, 17> result{};
        for (std::size_t len = 2, stage = 0; stage < result.size(); len <<= 1, ++stage)
            result[stage] = std::polar(1.f, static_cast<float>(-2 * pi / len));
        return result;
    }();
    const std::size_t n = a.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t b = n >> 1;
        for (; j & b; b >>= 1) j ^= b;
        j ^= b;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (std::size_t len = 2, stage = 0; len <= n; len <<= 1, ++stage) {
        const cf step = steps[stage];
        for (std::size_t i = 0; i < n; i += len) {
            cf w(1, 0);
            for (std::size_t j = 0; j < len / 2; ++j) {
                cf u = a[i + j], v = w * a[i + j + len / 2];
                a[i + j] = u + v;
                a[i + j + len / 2] = u - v;
                w *= step;
            }
        }
    }
}

std::vector<cf> reference(int samples, double fs, double bw, int mod) {
    std::vector<cf> ref(samples);
    const double slope = bw * bw / mod;
    for (int i = 0; i < samples; ++i) {
        const double t = i / fs;
        const double phase = -2 * pi * (-bw / 2 + .5 * slope * t) * t;
        ref[i] = std::polar(1.f, static_cast<float>(phase));
    }
    return ref;
}

const std::vector<cf>& cached_reference(int samples, double fs, double bw, int mod) {
    struct Cache {
        int samples;
        int mod;
        double fs;
        double bw;
        std::vector<cf> value;
    };
    thread_local std::vector<Cache> caches;
    const auto match = [&](const Cache& c) {
        return c.samples == samples && c.mod == mod && c.fs == fs && c.bw == bw;
    };
    auto found = std::find_if(caches.begin(), caches.end(), match);
    if (found == caches.end()) {
        if (caches.size() >= 4) caches.clear();
        caches.push_back({samples, mod, fs, bw, reference(samples, fs, bw, mod)});
        found = std::prev(caches.end());
    }
    return found->value;
}

std::vector<Candidate> detect_one(const std::vector<cf>& iq, double fs,
                                  const Config& cfg, bool inverted, std::size_t scan_samples,
                                  std::size_t w_begin, std::size_t w_end) {
    const int mod = 1 << cfg.sf;
    const int n = static_cast<int>(std::llround(mod * fs / cfg.bandwidth_hz));
    scan_samples = scan_samples ? std::min(scan_samples, iq.size()) : iq.size();
    if (n <= 0 || scan_samples < static_cast<std::size_t>(n) * 20) return {};
    const int hop = std::max(1, static_cast<int>(std::llround(n / 2.0)));
    const std::size_t windows = 1 + (scan_samples - n) / hop;
    w_end = std::min(w_end, windows);
    if (w_begin >= w_end) return {};
    const auto& ref = cached_reference(n, fs, cfg.bandwidth_hz, mod);
    std::vector<cf> work(mod);
    std::array<int, 2> last_bin{{-1, -1}}, streak{{0, 0}};
    std::array<float, 2> strongest{{0, 0}};
    std::vector<Candidate> found;
    // Warm up the 12-window history so chunk boundaries reproduce the serial result.
    const std::size_t warm = w_begin > 12 ? w_begin - 12 : 0;
    for (std::size_t w = warm; w < w_end; ++w) {
        const std::size_t start = w * static_cast<std::size_t>(hop);
        for (int k = 0; k < mod; ++k) {
            const std::size_t index = start + static_cast<std::size_t>(k) * n / mod;
            cf value = iq[index];
            if (inverted) value = std::conj(value);
            cf dechirped = value * ref[static_cast<std::size_t>(k) * n / mod];
            if (cfg.cfo_hz != 0) {
                const double phase = -2 * pi * cfg.cfo_hz * index / fs;
                dechirped *= std::polar(1.f, static_cast<float>(phase));
            }
            work[k] = dechirped;
        }
        fft(work);
        float peak = 0, sum = 0;
        int bin = 0;
        for (int k = 0; k < mod; ++k) {
            float power = std::norm(work[k]);
            sum += power;
            if (power > peak) { peak = power; bin = k; }
        }
        float sharpness = peak * mod / (sum + 1e-20f);
        const int r = static_cast<int>(w & 1);
        const int dist = last_bin[r] < 0 ? mod : std::abs(bin - last_bin[r]);
        bool same = sharpness > 40 && last_bin[r] >= 0 &&
                    std::min(dist, mod - dist) <= 2;
        streak[r] = same ? streak[r] + 1 : 0;
        strongest[r] = same ? std::max(strongest[r], sharpness) : sharpness;
        if (streak[r] == 5) {
            const std::size_t first = w >= 12 ? w - 12 : 0;
            if (first >= w_begin)
                found.push_back({first * static_cast<std::size_t>(hop), 6, inverted,
                                 bin, strongest[r]});
        } else if (same && streak[r] > 5 && !found.empty() && found.back().inverted == inverted &&
                   found.back().sample_offset + static_cast<std::size_t>(2 * hop * (streak[r] + 1)) >= start) {
            found.back().run_symbols = streak[r] + 1;
        }
        last_bin[r] = bin;
    }
    return found;
}

// Band-limited fractional interpolation. Output grid is exactly 2*BW samples/s;
// scale by the normalized tap sum for unit gain also near the block edges.
std::vector<cf> resample(const std::vector<cf>& x, double fs, double bw,
                         std::size_t first, std::size_t last, bool inverted, double cfo,
                         const std::vector<cf>* prefix = nullptr) {
    const double out_fs = 2 * bw;
    const std::size_t count = static_cast<std::size_t>(std::ceil((last - first) * out_fs / fs)) + 2;
    std::vector<cf> y(count);
    const std::size_t reused = prefix ? std::min(count, prefix->size()) : 0;
    if (reused) std::copy_n(prefix->begin(), reused, y.begin());
    const double cutoff = std::min(1., bw / fs) * .98;
    for (std::size_t i = reused; i < count; ++i) {
        const double t = first + i * fs / out_fs;
        const std::int64_t center = static_cast<std::int64_t>(std::floor(t));
        cf acc(0, 0);
        double weight = 0;
        for (int tap = -16; tap <= 16; ++tap) {
            std::int64_t index = center + tap;
            if (index < 0 || static_cast<std::uint64_t>(index) >= x.size()) continue;
            double d = t - index;
            double z = pi * cutoff * d;
            double sinc = std::abs(z) < 1e-9 ? 1. : std::sin(z) / z;
            double window = .5 + .5 * std::cos(pi * d / 17.);
            double h = cutoff * sinc * window;
            cf v = x[static_cast<std::size_t>(index)];
            if (inverted) v = std::conj(v);
            acc += v * static_cast<float>(h);
            weight += h;
        }
        if (std::abs(weight) > 1e-8) acc /= static_cast<float>(weight);
        if (cfo != 0) {
            const double phase = -2 * pi * cfo * t / fs;
            acc *= std::polar(1.f, static_cast<float>(phase));
        }
        y[i] = acc;
    }
    return y;
}

std::vector<int> gray(const std::vector<int>& raw, bool reduced, bool ldro, int mod) {
    std::vector<int> out(raw.size());
    int offset = 0, last = 1;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        int value = raw[i];
        if (ldro) {
            int delta = wrap(value - last, 4);
            offset -= delta < 2 ? delta : delta - 4;
            last = value;
            value = wrap(value + offset, mod);
        }
        int binary = wrap(value - 1, mod);
        if (reduced) binary /= 4;
        out[i] = binary ^ (binary >> 1);
    }
    return out;
}

std::vector<int> deinterleave(const std::vector<int>& symbols, int start, int count, int ppm) {
    std::vector<int> codewords(ppm, 0);
    const int mask = (1 << ppm) - 1;
    for (int i = 0; i < count; ++i) {
        int shift = i % ppm;
        int v = symbols[start + i] & mask;
        int rotated = shift ? ((v << shift) | (v >> (ppm - shift))) & mask : v;
        for (int k = 0; k < ppm; ++k)
            if (rotated & (1 << k)) codewords[k] |= 1 << i;
    }
    return codewords;
}

std::vector<int> hamming(const std::vector<int>& words, int rdd) {
    std::vector<int> out;
    out.reserve(words.size());
    for (int cw : words) {
        const auto parity = [](unsigned x) {
            x ^= x >> 4; x ^= x >> 2; x ^= x >> 1; return static_cast<int>(x & 1);
        };
        int syndrome = (parity(cw & 0x4b) << 2) | (parity(cw & 0x17) << 1) |
                       parity(cw & 0x2e);
        if (rdd == 7 || rdd == 8) {
            switch (syndrome) {
            case 3: cw ^= 4; break;
            case 5: cw ^= 8; break;
            case 6: cw ^= 1; break;
            case 7: cw ^= 2; break;
            default: break;
            }
        }
        out.push_back(cw & 15);
    }
    return out;
}

bool header_valid(const std::vector<int>& h) {
    if (h.size() < 5) return false;
    auto bit = [](int v, int k) { return (v >> k) & 1; };
    int n0 = h[0], n1 = h[1], n2 = h[2];
    int c4 = bit(n0,3)^bit(n0,2)^bit(n0,1)^bit(n0,0);
    int c3 = bit(n0,3)^bit(n1,3)^bit(n1,2)^bit(n1,1)^bit(n2,0);
    int c2 = bit(n0,2)^bit(n1,3)^bit(n1,0)^bit(n2,3)^bit(n2,1);
    int c1 = bit(n0,1)^bit(n1,2)^bit(n1,0)^bit(n2,2)^bit(n2,1)^bit(n2,0);
    int c0 = bit(n0,0)^bit(n1,1)^bit(n2,3)^bit(n2,2)^bit(n2,1)^bit(n2,0);
    return (h[3] & 14) == 0 && ((c4<<4)|(c3<<3)|(c2<<2)|(c1<<1)|c0) ==
           (((h[3]&1)<<4)|h[4]);
}

std::uint16_t crc16(const std::vector<std::uint8_t>& bytes, std::size_t length) {
    std::uint16_t crc = 0;
    for (std::size_t i = 0; i < length; ++i) {
        crc ^= static_cast<std::uint16_t>(bytes[i]) << 8;
        for (int j = 0; j < 8; ++j)
            crc = static_cast<std::uint16_t>((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
    }
    return crc;
}

struct Fine {
    const std::vector<cf>& y;
    const std::vector<cf>& ref;
    std::vector<cf> work;
    int n, bin_count;
    Fine(const std::vector<cf>& samples, const std::vector<cf>& chirp, int fft_size)
        : y(samples), ref(chirp), work(fft_size), n(static_cast<int>(chirp.size())),
          bin_count(fft_size / 2 - 2) {}
    int peak(double pos) {
        return peak_with_snr(pos).first;
    }
    std::pair<int, double> peak_with_snr(double pos) {
        auto rounded = static_cast<std::int64_t>(std::llround(pos));
        if (rounded < 0 || static_cast<std::uint64_t>(rounded) + n > y.size()) return {-1, 0.0};
        std::fill(work.begin(), work.end(), cf(0, 0));
        for (int i = 0; i < n; ++i) work[i] = y[rounded + i] * ref[i];
        fft(work);
        float best = -1;
        double best_power = 0.0, noise_sum = 0.0;
        int bin = 0;
        const int size = static_cast<int>(work.size());
        for (int k = 0; k < bin_count; ++k) {
            const float value = std::abs(work[k]) + std::abs(work[size - bin_count + k]);
            const double power = std::norm(work[k]) + std::norm(work[size - bin_count + k]);
            noise_sum += power;
            if (value > best) { best = value; best_power = power; bin = k; }
        }
        const double noise = (noise_sum - best_power) / std::max(1, bin_count - 1);
        const double snr_db = 10.0 * std::log10((best_power + 1e-20) / (noise + 1e-20));
        return {bin, snr_db};
    }
};

bool ldro_allowed(LdroMode mode, bool ldro, int sf, double bw) {
    if (mode == LdroMode::Both) return true;
    if (mode == LdroMode::Enabled) return ldro;
    if (mode == LdroMode::Disabled) return !ldro;
    return ldro == (static_cast<double>(1 << sf) / bw >= .016);
}
} // namespace

std::vector<Candidate> detect_candidates(const std::vector<cf>& iq, double fs,
                                         const Config& cfg, std::size_t scan_samples) {
    validate(fs, cfg);
    scan_samples = scan_samples ? std::min(scan_samples, iq.size()) : iq.size();
    const int mod = 1 << cfg.sf;
    const int n = static_cast<int>(std::llround(mod * fs / cfg.bandwidth_hz));
    // Detection stays single-threaded: a chunked FFTW variant was not deterministic
    // under concurrent load, and a silent change in packet recovery is worse than
    // lower CPU use. The verified speedups are FFTW plans and header-first resampling.
    std::vector<Candidate> found;
    if (n <= 0 || scan_samples < static_cast<std::size_t>(n) * 20) return found;
    const int hop = std::max(1, static_cast<int>(std::llround(n / 2.0)));
    const std::size_t windows = 1 + (scan_samples - n) / hop;
    if (cfg.iq_mode != IqMode::Inverted)
        found = detect_one(iq, fs, cfg, false, scan_samples, 0, windows);
    if (cfg.iq_mode != IqMode::Normal) {
        auto v = detect_one(iq, fs, cfg, true, scan_samples, 0, windows);
        found.insert(found.end(), v.begin(), v.end());
    }
    return found;
}

std::vector<Packet> decode_window(const std::vector<cf>& iq, double fs,
                                  const Config& cfg, const Candidate* candidate) {
    validate(fs, cfg);
    const int mod = 1 << cfg.sf;
    std::vector<Candidate> candidates = candidate ? std::vector<Candidate>{*candidate} :
                                              detect_candidates(iq, fs, cfg);
    std::vector<Packet> packets;
    const int n = 2 * mod, fft_size = 1 << static_cast<int>(std::ceil(std::log2(n * 10)));
    const double scale = static_cast<double>(fft_size) / n;
    const double sf_samples = static_cast<double>(mod) * fs / cfg.bandwidth_hz;
    const auto& ref = cached_reference(n, 2 * cfg.bandwidth_hz, cfg.bandwidth_hz, mod);
    for (const Candidate& c : candidates) {
        if ((c.inverted && cfg.iq_mode == IqMode::Normal) ||
            (!c.inverted && cfg.iq_mode == IqMode::Inverted) || c.sample_offset >= iq.size()) continue;
        // Resample only the section needed by the candidate; never copy a full recording.
        const std::size_t margin = static_cast<std::size_t>(std::ceil((cfg.timing_search_symbols + 3) * sf_samples));
        const std::size_t first = c.sample_offset > margin ? c.sample_offset - margin : 0;
        // Most candidates fail the header check: resample only the preamble and header first.
        const std::size_t header_end = std::min(iq.size(), c.sample_offset +
            static_cast<std::size_t>(std::ceil((cfg.timing_search_symbols + 26) * sf_samples)));
        auto header_y = resample(iq, fs, cfg.bandwidth_hz, first, header_end, c.inverted, cfg.cfo_hz);
        Fine fine(header_y, ref, fft_size);
        const double around = (static_cast<double>(c.sample_offset) - first) * 2 * cfg.bandwidth_hz / fs;
        bool accepted = false;
        const int step_count = static_cast<int>(std::llround(cfg.timing_search_symbols * 4));
        for (int step = -step_count; step <= step_count && !accepted; ++step) {
            const double offset = step * .25;
            double p0 = around + offset * n;
            std::array<int, 8> pre{};
            double preamble_snr_sum = 0.0;
            int preamble_snr_count = 0;
            bool complete = true;
            for (int i = 0; i < 8; ++i) {
                const auto peak = fine.peak_with_snr(p0 + i * n);
                pre[i] = peak.first;
                if (pre[i] < 0) { complete = false; break; }
                preamble_snr_sum += peak.second;
                ++preamble_snr_count;
            }
            if (!complete) continue;
            std::array<int, 6> sorted{};
            std::copy(pre.begin() + 1, pre.begin() + 7, sorted.begin());
            std::sort(sorted.begin(), sorted.end());
            int cfo = sorted[3], agrees = 0;
            for (int bin : pre) {
                int d = wrap(bin - cfo, fine.bin_count);
                if (std::min(d, fine.bin_count - d) <= 20) ++agrees;
            }
            if (agrees < 6) continue;
            for (double header_pos : {12.25, 11.25, 13.25}) {
                std::vector<int> symbols;
                symbols.reserve(1024);
                for (int i = 0; i < 8; ++i) {
                    int bin = fine.peak(p0 + (header_pos + i) * n);
                    if (bin < 0) break;
                    symbols.push_back(wrap(static_cast<int>(std::llround(wrap(bin - cfo, fine.bin_count) / scale)), mod));
                }
                if (symbols.size() != 8) continue;
                auto head_gray = gray(symbols, true, true, mod);
                auto head = hamming(deinterleave(head_gray, 0, 8, cfg.sf - 2), 8);
                if (!header_valid(head)) continue;
                const int length = head[0] * 16 + head[1];
                const int cr = head[2] >> 1;
                const int has_crc = head[2] & 1;
                // This profile's CRC calculation consumes the final two payload bytes.
                // Reject shorter headers before any size_t arithmetic or indexing.
                if (length < 2 || cr < 1 || cr > 4 || !has_crc) continue;
                for (bool ldro : {true, false}) {
                    if (!ldro_allowed(cfg.ldro_mode, ldro, cfg.sf, cfg.bandwidth_hz)) continue;
                    const int ppm = cfg.sf - (ldro ? 2 : 0);
                    const int ndata = 2 * length + 4;
                    const int block_count = (ndata - (cfg.sf - 2 - 5) + ppm - 1) / ppm;
                    const int total = 8 + block_count * (cr + 4);
                    if (total > 1024) continue;
                    const double last_symbol = p0 + (header_pos + total - 1) * n;
                    if (last_symbol < 0) continue;
                    const double required = first + (last_symbol + n + 2) * fs / (2 * cfg.bandwidth_hz);
                    if (required > iq.size()) continue;
                    const std::size_t payload_end = std::min(iq.size(),
                        static_cast<std::size_t>(std::ceil(required)) + 16);
                    auto payload_y = resample(iq, fs, cfg.bandwidth_hz, first,
                                              payload_end, c.inverted, cfg.cfo_hz, &header_y);
                    Fine payload_fine(payload_y, ref, fft_size);
                    for (int i = 8; i < total; ++i) {
                        int bin = payload_fine.peak(p0 + (header_pos + i) * n);
                        if (bin < 0) break;
                        symbols.push_back(wrap(static_cast<int>(std::llround(wrap(bin - cfo, fine.bin_count) / scale)), mod));
                    }
                    if (static_cast<int>(symbols.size()) != total) {
                        symbols.resize(8);
                        continue;
                    }
                    auto bits = gray(symbols, ldro, ldro, mod);
                    std::copy(head_gray.begin(), head_gray.end(), bits.begin());
                    std::vector<int> nibs(head.begin() + 5, head.end());
                    for (int i = 8; i < total; i += cr + 4) {
                        auto block = hamming(deinterleave(bits, i, cr + 4, ppm), cr + 4);
                        nibs.insert(nibs.end(), block.begin(), block.end());
                    }
                    if (static_cast<int>(nibs.size()) < ndata) {
                        symbols.resize(8);
                        continue;
                    }
                    std::vector<std::uint8_t> raw(ndata / 2);
                    for (int i = 0; i < ndata / 2; ++i)
                        raw[i] = static_cast<std::uint8_t>(nibs[2*i] | (nibs[2*i+1] << 4));
                    std::vector<std::uint8_t> payload(raw.begin(), raw.begin() + length);
                    unsigned state = 255;
                    for (auto& value : payload) {
                        value ^= static_cast<std::uint8_t>(state);
                        state = ((state << 1) & 255u) ^ ((state >> 7) & 1u) ^
                                ((state >> 5) & 1u) ^ ((state >> 4) & 1u) ^ ((state >> 3) & 1u);
                    }
                    std::uint16_t calculated = crc16(payload, payload.size() - 2) ^
                        payload[length-1] ^ (static_cast<std::uint16_t>(payload[length-2]) << 8);
                    std::uint16_t received = raw[length] | (static_cast<std::uint16_t>(raw[length+1]) << 8);
                    if (calculated == received) {
                        const int signed_bin = cfo > fine.bin_count / 2 ? cfo - fine.bin_count : cfo;
                        const double cfo_hz = cfg.cfo_hz + signed_bin * (2 * cfg.bandwidth_hz / fft_size);
                        const auto precise = static_cast<std::size_t>(std::max<std::int64_t>(0,
                            static_cast<std::int64_t>(first) +
                            std::llround(p0 * fs / (2 * cfg.bandwidth_hz))));
                        packets.push_back({std::move(payload), precise, offset, header_pos,
                                           cfo_hz, cfo, cr, received,
                                           preamble_snr_count ? preamble_snr_sum / preamble_snr_count : 0.0,
                                           c.inverted, ldro});
                        accepted = true;
                        break;
                    }
                    symbols.resize(8);
                }
                if (accepted) break;
            }
        }
    }
    return packets;
}
} // namespace lora
