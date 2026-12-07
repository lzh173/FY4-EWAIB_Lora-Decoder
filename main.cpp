#include "lora_iq.h"
#include "lora_decoder.h"
#include "lora_business.h"
#include "imgui.h"
#include "backends/imgui_impl_glfw.h"
#include "backends/imgui_impl_opengl3.h"
#include <GLFW/glfw3.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <exception>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#endif
namespace fs = std::filesystem;

namespace {
struct Result {
    double time = 0;
    lora::Packet packet;
};
struct State {
    std::mutex mutex;
    std::thread worker;
    std::atomic<bool> stop{false};
    bool running = false;
    bool finished = false;
    std::string status = "就绪";
    std::string error;
    std::string input;
    std::uint64_t samples_read = 0;
    std::uint64_t total_samples = 0;
    std::uint64_t candidates = 0;
    double rate = 0;
    std::vector<Result> packets;
    lora::Assembler business;
    ~State() { stop = true; if(worker.joinable()) worker.join(); }
};
struct Settings {
    char path[2048] = {};
    int format = 0;
    int sample_rate = 2880000;
    int sf = 9;
    double bw = 812500;
    int polarity = 2;
    int ldro = 3;
    double cfo = 0;
    double max_seconds = 0;
    int decode_threads = 0; // 0 = automatic, 1 = deterministic serial mode
};
const char* formats[] = {"自动识别", "CS8", "ZIQ", "WAV 16-bit IQ"};
const char* polarities[] = {"原始 IQ", "Q 反相", "两者都试"};
const char* ldro_modes[] = {"自动", "开启", "关闭", "两者都试"};
std::string hex(const std::vector<std::uint8_t>& bytes, std::size_t max_bytes = 64) {
    std::ostringstream s;
    for(std::size_t i=0;i<std::min(bytes.size(),max_bytes);++i)
        s << (i ? " " : "") << std::hex << std::setw(2) << std::setfill('0') << unsigned(bytes[i]);
    if(bytes.size()>max_bytes) s << " ...";
    return s.str();
}
std::string ascii(const std::vector<std::uint8_t>& bytes, std::size_t max_bytes = 256) {
    std::string out;
    for(std::size_t i=0;i<std::min(bytes.size(),max_bytes);++i)
        out += bytes[i]>=32 && bytes[i]<=126 ? static_cast<char>(bytes[i]) : '.';
    return out;
}
std::string fingerprint(const std::vector<std::uint8_t>& bytes) {
    std::uint64_t value=14695981039346656037ull;
    for(auto byte:bytes) { value^=byte; value*=1099511628211ull; }
    std::ostringstream s; s << std::hex << std::setw(16) << std::setfill('0') << value;
    return s.str();
}
std::string filename(const Result& r,std::size_t index) {
    std::ostringstream s;
    s << "packet_" << std::setw(5) << std::setfill('0') << index << "_"
      << std::fixed << std::setprecision(3) << r.time << "s_"
      << fingerprint(r.packet.payload) << ".bin";
    return s.str();
}
bool export_packets(const std::vector<Result>& packets,const fs::path& directory,int only,std::string& error) {
    std::error_code ec;
    fs::create_directories(directory,ec);
    if(ec) { error=ec.message(); return false; }
    if(packets.empty()) { error="没有可导出的 CRC 有效包"; return false; }
    std::ofstream csv(directory/"packets.csv",std::ios::binary|std::ios::trunc);
    if(!csv) { error="无法写入 packets.csv，请检查目录权限"; return false; }
    csv << "time_s,payload_bytes,crc_hex,snr_db,rate,ldro,inverted,filename\r\n";
    for(std::size_t i=0;i<packets.size();++i) {
        if(only>=0 && static_cast<int>(i)!=only) continue;
        const auto& r=packets[i]; const auto name=filename(r,i);
        std::ofstream file(directory/name,std::ios::binary|std::ios::trunc);
        if(!file) { error="Cannot write " + name; return false; }
        file.write(reinterpret_cast<const char*>(r.packet.payload.data()),static_cast<std::streamsize>(r.packet.payload.size()));
        if(!file) { error="Write failed: " + name; return false; }
        csv << std::fixed << std::setprecision(6) << r.time << ',' << r.packet.payload.size()
            << ',' << std::hex << r.packet.payload_crc << std::dec << ',' << std::fixed << std::setprecision(2)
            << r.packet.snr_db << ',' << r.packet.coding_rate << ',' << int(r.packet.ldro)
            << ',' << int(r.packet.inverted) << ',' << name << "\r\n";
    }
    if(!csv) { error="写入 packets.csv 失败"; return false; }
    error.clear();
    return true;
}
std::vector<std::vector<lora::Packet>> decode_candidates_parallel(
    const std::vector<std::complex<float>>& data, double fsample, const lora::Config& config,
    const std::vector<lora::Candidate>& candidates, int requested_threads, std::atomic<bool>& stop) {
    std::vector<std::vector<lora::Packet>> slots(candidates.size());
    if (candidates.empty()) return slots;
    const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
    const unsigned wanted = requested_threads <= 0 ? cores : std::min<unsigned>(cores, static_cast<unsigned>(requested_threads));
    const unsigned workers = std::max(1u, std::min<unsigned>(wanted, static_cast<unsigned>(candidates.size())));
    if (workers == 1) {
        for (std::size_t i = 0; i < candidates.size() && !stop; ++i)
            slots[i] = lora::decode_window(data, fsample, config, &candidates[i]);
        return slots;
    }
    std::atomic<std::size_t> next{0};
    std::exception_ptr failure;
    std::mutex failure_mutex;
    std::mutex exit_mutex;
    std::condition_variable exit_cv;
    unsigned finished_workers = 0;
    bool release_workers = false;
    std::vector<std::thread> pool;
    pool.reserve(workers);
    try {
        for (unsigned worker = 0; worker < workers; ++worker) {
            pool.emplace_back([&] {
                try {
                    for (;;) {
                        if (stop) break;
                        const auto index = next.fetch_add(1);
                        if (index >= candidates.size()) break;
                        slots[index] = lora::decode_window(data, fsample, config, &candidates[index]);
                    }
                } catch (...) {
                    std::lock_guard<std::mutex> lock(failure_mutex);
                    if (!failure) failure = std::current_exception();
                    stop = true;
                }
                std::unique_lock<std::mutex> exit_lock(exit_mutex);
                ++finished_workers;
                exit_cv.notify_all();
                exit_cv.wait(exit_lock,[&] { return release_workers; });
            });
        }
    } catch (...) {
        stop = true;
        {
            std::lock_guard<std::mutex> lock(exit_mutex);
            release_workers = true;
        }
        exit_cv.notify_all();
        for (auto& thread : pool) if (thread.joinable()) thread.join();
        throw;
    }
    {
        std::unique_lock<std::mutex> lock(exit_mutex);
        exit_cv.wait(lock,[&] { return finished_workers == workers; });
        release_workers = true;
    }
    exit_cv.notify_all();
    for (auto& thread : pool) thread.join();
    if (failure) std::rethrow_exception(failure);
    return slots;
}
void scan(State& state,std::string path,lora::iq::Format format,std::uint64_t cs8_rate,
          lora::Config config,double max_seconds,int decode_threads) {
    try {
    lora::iq::Reader reader;
    std::string error;
    if(!reader.open(path,format,cs8_rate,error)) {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.error=error; state.status="打开失败"; state.running=false; state.finished=true; return;
    }
    const auto meta=reader.metadata();
    const double fsample=static_cast<double>(meta.sample_rate);
    if(!std::isfinite(config.bandwidth_hz) || config.bandwidth_hz<=0 ||
       fsample<config.bandwidth_hz || !std::isfinite(config.cfo_hz) ||
       !std::isfinite(max_seconds) || max_seconds<0)
        throw std::invalid_argument("Invalid bandwidth, sample rate, CFO, or time limit");
    // Worst-case explicit-header CR 4/8, 255 payload bytes and CRC.
    const int ppm=std::max(1,config.sf-2);
    const int symbols=8+8*((514+ppm-1)/ppm)+14;
    const double symbol_s=std::ldexp(1.0,config.sf)/config.bandwidth_hz;
    const double requested=(symbols*symbol_s+.03)*fsample;
    constexpr double max_buffer_samples=12'000'000;
    if(!std::isfinite(requested) || requested+fsample>max_buffer_samples)
        throw std::invalid_argument("Packet window exceeds 12 million IQ samples; increase BW or reduce SF/sample rate");
    const std::size_t window=static_cast<std::size_t>(std::ceil(requested));
    const std::size_t advance=static_cast<std::size_t>(std::ceil(1.0*fsample));
    const std::size_t read_size=std::min<std::size_t>(advance,262144);
    const std::uint64_t limit=max_seconds>0 ? static_cast<std::uint64_t>(max_seconds*fsample) : 0;
    std::vector<std::complex<float>> data;
    data.reserve(window + advance + read_size);
    std::uint64_t start=0,seen=0,candidate_count=0;
    std::vector<Result> results;
    results.reserve(1024);
    lora::iq::Block block;
    auto report=[&](const std::string& message,bool finished=false) {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.status=message; state.samples_read=seen; state.candidates=candidate_count;
        if(state.packets.size()<results.size())
            state.packets.insert(state.packets.end(),results.begin()+static_cast<std::ptrdiff_t>(state.packets.size()),results.end());
        else if(state.packets.size()>results.size()) state.packets=results;
        state.finished=finished; state.running=!finished;
    };
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.total_samples=meta.total_samples; state.rate=fsample; state.status="正在扫描";
    }
    bool eof=false;
    while(!state.stop) {
        while(!eof && data.size()<window+advance && !state.stop) {
            block.samples.clear();
            const std::size_t needed=limit ? static_cast<std::size_t>(std::min<std::uint64_t>(read_size,limit-seen)) : read_size;
            if(needed==0) { eof=true; break; }
            if(!reader.read(block,needed,error)) {
                std::lock_guard<std::mutex> lock(state.mutex);
                state.error=error; state.status="读取失败"; state.running=false; state.finished=true; return;
            }
            if(block.samples.empty()) { eof=true; break; }
            seen+=block.samples.size();
            data.insert(data.end(),block.samples.begin(),block.samples.end());
            if(limit && seen>=limit) eof=true;
        }
        if(state.stop) break;
        if(data.empty()) break;
        const std::size_t range=eof ? data.size() : std::min(advance,data.size());
        const std::size_t lookahead=static_cast<std::size_t>(std::ceil(24*symbol_s*fsample));
        const std::size_t scan_samples=eof ? data.size() : std::min(data.size(),range+lookahead);
        auto found=lora::detect_candidates(data,fsample,config,scan_samples);
        const std::size_t header_samples=static_cast<std::size_t>(std::ceil(16*symbol_s*fsample));
        found.erase(std::remove_if(found.begin(),found.end(),[&](const lora::Candidate& candidate) {
            return candidate.sample_offset>=range || data.size()-candidate.sample_offset<header_samples;
        }),found.end());
        candidate_count+=found.size();
        // Candidate decoding is independent. Results are merged in original candidate order.
        auto decoded=decode_candidates_parallel(data,fsample,config,found,decode_threads,state.stop);
        for(auto& packets:decoded) {
            if(state.stop) break;
            for(auto& packet:packets) {
                double time=static_cast<double>(start+packet.sample_offset)/fsample;
                const bool duplicate=std::any_of(results.begin(),results.end(),[&](const Result& previous) {
                    return std::abs(previous.time-time)<.02 && previous.packet.payload==packet.payload;
                });
                if(!duplicate) {
                    state.business.ingest(packet.payload,time);
                    results.push_back({time,std::move(packet)});
                }
            }
        }
        if(eof) break;
        std::size_t remove=std::min(advance,data.size());
        data.erase(data.begin(),data.begin()+static_cast<std::ptrdiff_t>(remove));
        start+=remove;
        report("正在扫描");
    }
    report(state.stop ? "已停止" : "扫描完成",true);
    } catch(const std::exception& ex) {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.error=ex.what(); state.status="解码失败"; state.running=false; state.finished=true;
    } catch(...) {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.error="Unknown decoder failure"; state.status="解码失败"; state.running=false; state.finished=true;
    }
}
void start(State& state,const Settings& settings) {
    if(state.worker.joinable()) state.worker.join();
    state.stop=false;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.packets.clear(); state.error.clear(); state.candidates=0; state.samples_read=0;
        state.business.clear();
        state.running=true; state.finished=false; state.status="正在打开"; state.input=settings.path;
    }
    lora::Config config;
    config.sf=settings.sf; config.bandwidth_hz=settings.bw; config.cfo_hz=settings.cfo;
    config.iq_mode=static_cast<lora::IqMode>(settings.polarity);
    config.ldro_mode=static_cast<lora::LdroMode>(settings.ldro);
    state.worker=std::thread(scan,std::ref(state),std::string(settings.path),
          static_cast<lora::iq::Format>(settings.format),static_cast<std::uint64_t>(settings.sample_rate),
          config,settings.max_seconds,settings.decode_threads);
}
#ifdef _WIN32
bool browse(char* path,std::size_t capacity) {
    wchar_t chosen[32768]={};
    OPENFILENAMEW dialog{}; dialog.lStructSize=sizeof(dialog);
    dialog.lpstrFile=chosen; dialog.nMaxFile=32768;
    dialog.lpstrFilter=L"IQ baseband\0*.cs8;*.ziq;*.wav\0All files\0*.*\0";
    dialog.Flags=OFN_FILEMUSTEXIST|OFN_PATHMUSTEXIST;
    if(!GetOpenFileNameW(&dialog)) return false;
    const auto utf8=fs::path(chosen).u8string();
    if(utf8.size()>=capacity) return false;
    std::memcpy(path,utf8.c_str(),utf8.size()+1);
    return true;
}
bool browse_directory(char* path,std::size_t capacity) {
    BROWSEINFOW dialog{};
    dialog.lpszTitle=L"选择解码结果保存文件夹";
    dialog.ulFlags=BIF_RETURNONLYFSDIRS|BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE selected=SHBrowseForFolderW(&dialog);
    if(!selected) return false;
    wchar_t chosen[MAX_PATH]{};
    const bool ok=SHGetPathFromIDListW(selected,chosen)!=FALSE;
    CoTaskMemFree(selected);
    if(!ok) return false;
    const auto utf8=fs::path(chosen).u8string();
    if(utf8.size()>=capacity) return false;
    std::memcpy(path,utf8.c_str(),utf8.size()+1);
    return true;
}
#endif
int cli(int argc,char** argv) {
    Settings settings; std::string output; bool rate_given=false;
    for(int i=1;i<argc;++i) {
        std::string key=argv[i];
        if(key=="--help") {
            std::cout << "lora_baseband --input FILE --rate SPS --bw HZ --sf 9 --output DIR [--format auto|cs8|ziq|wav] [--iq normal|invert|both] [--ldro auto|on|off|both] [--seconds N] [--decode-threads N]\n";
            return 0;
        }
        if(i+1>=argc) { std::cerr << "Missing value: " << key << '\n'; return 2; }
        std::string val=argv[++i];
        try {
            if(key=="--input") std::snprintf(settings.path,sizeof(settings.path),"%s",val.c_str());
            else if(key=="--rate") { settings.sample_rate=std::stoi(val); rate_given=true; }
            else if(key=="--bw") settings.bw=std::stod(val);
            else if(key=="--sf") settings.sf=std::stoi(val);
            else if(key=="--output") output=val;
            else if(key=="--seconds") settings.max_seconds=std::stod(val);
            else if(key=="--decode-threads") settings.decode_threads=std::stoi(val);
            else if(key=="--format") { if(val=="auto")settings.format=0; else if(val=="cs8")settings.format=1; else if(val=="ziq")settings.format=2; else if(val=="wav")settings.format=3; else throw std::invalid_argument("format"); }
            else if(key=="--iq") { if(val=="normal")settings.polarity=0; else if(val=="invert")settings.polarity=1; else if(val=="both")settings.polarity=2; else throw std::invalid_argument("iq"); }
            else if(key=="--ldro") { if(val=="auto")settings.ldro=0; else if(val=="on")settings.ldro=1; else if(val=="off")settings.ldro=2; else if(val=="both")settings.ldro=3; else throw std::invalid_argument("ldro"); }
            else { std::cerr << "Unknown option: " << key << '\n'; return 2; }
        } catch(const std::exception&) { std::cerr << "Invalid value: " << key << '=' << val << '\n';return 2; }
    }
    const bool raw_cs8 = settings.format==1 || (settings.format==0 &&
        fs::path(settings.path).extension()==".cs8");
    if(!settings.path[0] || output.empty() || settings.sf<7 || settings.sf>12 ||
       (raw_cs8 && (!rate_given || settings.sample_rate<=0)) ||
       !std::isfinite(settings.bw) || settings.bw<=0 ||
       !std::isfinite(settings.cfo) || !std::isfinite(settings.max_seconds) || settings.max_seconds<0 || settings.decode_threads<0 || settings.decode_threads>256) {
        std::cerr << "Input, output, SF7..12, bandwidth and explicit --rate for raw CS8 required; use --help\n";return 2;
    }
    if(raw_cs8 && settings.bw>settings.sample_rate) {
        std::cerr << "Bandwidth must not exceed CS8 sample rate\n";return 2;
    }
    State state; start(state,settings);
    for(;;) {
        bool running; std::string error,status; std::size_t found; std::uint64_t read;
        { std::lock_guard<std::mutex> lock(state.mutex);
          running=state.running;error=state.error;status=state.status;found=state.packets.size();read=state.samples_read; }
        if(!running) {
            if(state.worker.joinable()) state.worker.join();
            if(!error.empty()) { std::cerr << error << '\n'; return 1; }
            std::string export_error;
            if(!export_packets(state.packets,output,-1,export_error)) {std::cerr<<export_error<<'\n';return 1;}
            std::cout << "Complete: " << found << " CRC-valid packets, " << read << " IQ samples, output " << output << '\n';
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}
void gui(int argc,char** argv) {
    if(!glfwInit()) {std::cerr<<"GLFW failed\n"; return;}
#ifdef __APPLE__
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR,3); glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR,2);
    glfwWindowHint(GLFW_OPENGL_PROFILE,GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT,GL_TRUE);
    const char* glsl_version="#version 150";
#else
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR,3); glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR,3);
    const char* glsl_version="#version 130";
#endif
    GLFWwindow* window=glfwCreateWindow(1100,760,"LoRa Baseband Decoder",nullptr,nullptr);
    if(!window) {glfwTerminate();return;}
    glfwMakeContextCurrent(window);glfwSwapInterval(1);
    IMGUI_CHECKVERSION();ImGui::CreateContext();
    ImGuiIO& io=ImGui::GetIO();ImGui::StyleColorsDark();
    ImGuiStyle& style=ImGui::GetStyle();
    style.WindowPadding=ImVec2(16,12);style.FramePadding=ImVec2(9,6);
    style.ItemSpacing=ImVec2(10,7);style.FrameRounding=3;style.WindowRounding=0;
    style.Colors[ImGuiCol_WindowBg]=ImVec4(.095f,.11f,.12f,1);
    style.Colors[ImGuiCol_Header]=ImVec4(.16f,.29f,.29f,1);
    style.Colors[ImGuiCol_HeaderHovered]=ImVec4(.21f,.39f,.38f,1);
    style.Colors[ImGuiCol_Button]=ImVec4(.17f,.36f,.35f,1);
    style.Colors[ImGuiCol_ButtonHovered]=ImVec4(.21f,.44f,.43f,1);
    style.Colors[ImGuiCol_FrameBg]=ImVec4(.14f,.17f,.18f,1);
#ifdef _WIN32
    const char* fonts[]={"C:/Windows/Fonts/msyh.ttc","C:/Windows/Fonts/simhei.ttf"};
    for(const char* path:fonts) {
        if(fs::exists(path) && io.Fonts->AddFontFromFileTTF(path,17.f,nullptr,
                                                      io.Fonts->GetGlyphRangesChineseFull())) break;
    }
#endif
    if(io.Fonts->Fonts.empty()) io.Fonts->AddFontDefault();
    ImGui_ImplGlfw_InitForOpenGL(window,true);ImGui_ImplOpenGL3_Init(glsl_version);
    State state;Settings settings;
    if(argc>1 && argv[1][0]!='-')std::snprintf(settings.path,sizeof(settings.path),"%s",argv[1]);
    int selected=-1;char export_path[2048]={};
    std::string ui_error,ui_notice,export_source;
    std::vector<Result> packets;
    std::vector<lora::CompletedFile> business_files;
    int selected_business=-1;
    char business_path[2048] = {};
    GLuint business_texture=0;
    std::uint32_t business_texture_id=0;
    auto release_business_texture=[&]() { if(business_texture) { glDeleteTextures(1,&business_texture); business_texture=0; } business_texture_id=0; };
    auto default_export=[&]() {
        if(!settings.path[0]) return;
        try {
            const auto folder=(fs::current_path()/"decoded").u8string();
            if(folder.size()<sizeof(export_path)) {
                std::memcpy(export_path,folder.c_str(),folder.size()+1);
                export_source=settings.path;
            }
        } catch(const fs::filesystem_error&) {}
    };
    default_export();
    while(!glfwWindowShouldClose(window)) {
        glfwPollEvents();ImGui_ImplOpenGL3_NewFrame();ImGui_ImplGlfw_NewFrame();ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0,0)); ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("解码工作台",nullptr,ImGuiWindowFlags_NoDecoration|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoResize);
        ImGui::TextUnformatted("LoRa 基带解码");
        ImGui::SameLine();ImGui::TextDisabled("显式包头 / 载荷 CRC");
        ImGui::Separator();
        ImGui::TextUnformatted("输入文件");
        ImGui::SetNextItemWidth(-104);ImGui::InputText("##file",settings.path,sizeof(settings.path));
        ImGui::SameLine();
#ifdef _WIN32
        if(ImGui::Button("浏览...",ImVec2(90,0))) browse(settings.path,sizeof(settings.path));
#endif
        if(settings.path[0] && export_source!=settings.path) default_export();
        const float field=std::max(130.f,(ImGui::GetContentRegionAvail().x-36.f)/4.f);
        auto begin_field=[&](int col,const char* label) {
            if(col) ImGui::SameLine();
            ImGui::BeginGroup();ImGui::TextUnformatted(label);ImGui::SetNextItemWidth(field);
        };
        begin_field(0,"格式");ImGui::Combo("##format",&settings.format,formats,4);ImGui::EndGroup();
        begin_field(1,"采样率 SPS");ImGui::InputInt("##rate",&settings.sample_rate,0);ImGui::EndGroup();
        begin_field(2,"带宽 Hz");ImGui::InputDouble("##bw",&settings.bw,0,0,"%.0f");ImGui::EndGroup();
        begin_field(3,"扩频 SF");ImGui::InputInt("##sf",&settings.sf,0);ImGui::EndGroup();
        begin_field(0,"IQ 方向");ImGui::Combo("##iq",&settings.polarity,polarities,3);ImGui::EndGroup();
        begin_field(1,"LDRO");ImGui::Combo("##ldro",&settings.ldro,ldro_modes,4);ImGui::EndGroup();
        begin_field(2,"频偏 Hz");ImGui::InputDouble("##cfo",&settings.cfo,0,0,"%.1f");ImGui::EndGroup();
        begin_field(3,"时长上限 s");ImGui::InputDouble("##seconds",&settings.max_seconds,0,0,"%.1f");ImGui::EndGroup();
        ImGui::TextUnformatted("精解码线程（0=自动）");ImGui::SameLine();ImGui::SetNextItemWidth(110);ImGui::InputInt("##decode_threads",&settings.decode_threads,0);
        bool running;std::string status,error;std::uint64_t processed,total,candidates;double rate;
        {std::lock_guard<std::mutex> lock(state.mutex);
         running=state.running;status=state.status;error=state.error;processed=state.samples_read;
         total=state.total_samples;candidates=state.candidates;rate=state.rate;
         if(packets.size()<state.packets.size())
             packets.insert(packets.end(),state.packets.begin()+static_cast<std::ptrdiff_t>(packets.size()),state.packets.end());
         else if(packets.size()>state.packets.size()) packets=state.packets;}
        ImGui::Separator();
        if(!running) {
            if(ImGui::Button("开始解码",ImVec2(118,34))) {
                if(!settings.path[0] || settings.sample_rate<1 || settings.sf<7 || settings.sf>12 ||
                   !std::isfinite(settings.bw) || settings.bw<=0 ||
                   !std::isfinite(settings.cfo) || !std::isfinite(settings.max_seconds) || settings.max_seconds<0 || settings.decode_threads<0 || settings.decode_threads>256 ||
                   ((settings.format==1 || (settings.format==0 && fs::path(settings.path).extension()==".cs8")) &&
                    settings.bw>settings.sample_rate))
                    ui_error="请检查文件、采样率、带宽、SF 7..12、频偏和时长";
                else {ui_error.clear();ui_notice.clear();selected=-1;packets.clear();start(state,settings);}
            }
        } else if(ImGui::Button("停止扫描",ImVec2(118,34)))state.stop=true;
        ImGui::SameLine();ImGui::Text("%s    候选 %llu    CRC 有效包 %zu",status.c_str(),
                              static_cast<unsigned long long>(candidates),packets.size());
        if(rate>0) {
            const double duration=processed/rate;
            const double available=total ? static_cast<double>(total)/rate : 0;
            const double target=settings.max_seconds>0 ?
                (available>0 ? std::min(available,settings.max_seconds) : settings.max_seconds) : available;
            if(target>0) ImGui::ProgressBar(std::min(1.0f,static_cast<float>(duration/target)),ImVec2(-1,0));
            if(target>0) ImGui::Text("已扫描 %.2f / %.2f 秒",duration,target);
            else ImGui::Text("已扫描 %.2f 秒",duration);
        }
        if(!error.empty() || !ui_error.empty())ImGui::TextColored(ImVec4(1,.46,.45,1),"%s",(!error.empty()?error:ui_error).c_str());
        business_files=state.business.files();
         const auto applied_business_path=state.business.output_directory();
         const bool business_persisted=!applied_business_path.empty();
         if(selected_business>=static_cast<int>(business_files.size())) { selected_business=-1; release_business_texture(); }
         ImGui::Separator();
         if(ImGui::BeginTable("workspace_split",2,ImGuiTableFlags_BordersInnerV|ImGuiTableFlags_Resizable,ImVec2(-1,-1))) {
         ImGui::TableSetupColumn("packet_pane",ImGuiTableColumnFlags_WidthStretch,1.7f);
         ImGui::TableSetupColumn("business_pane",ImGuiTableColumnFlags_WidthStretch,1.0f);
         ImGui::TableNextRow();ImGui::TableSetColumnIndex(0);
         ImGui::BeginChild("packet_workspace",ImVec2(0,0),false);
         ImGui::Text("数据包  %zu",packets.size());
        const float table_height=std::max(120.f,ImGui::GetContentRegionAvail().y-228.f);
        if(ImGui::BeginTable("packets",7,ImGuiTableFlags_RowBg|ImGuiTableFlags_BordersInnerH|ImGuiTableFlags_ScrollY|ImGuiTableFlags_Resizable,ImVec2(-1,table_height))) {
            ImGui::TableSetupColumn("时间 / 秒",ImGuiTableColumnFlags_WidthFixed,115.f);
            ImGui::TableSetupColumn("字节",ImGuiTableColumnFlags_WidthFixed,70.f);
            ImGui::TableSetupColumn("编码率",ImGuiTableColumnFlags_WidthFixed,80.f);
            ImGui::TableSetupColumn("LDRO",ImGuiTableColumnFlags_WidthFixed,65.f);
            ImGui::TableSetupColumn("CRC",ImGuiTableColumnFlags_WidthFixed,82.f);
            ImGui::TableSetupColumn("SNR",ImGuiTableColumnFlags_WidthFixed,68.f);
            ImGui::TableSetupColumn("ASCII 预览");ImGui::TableHeadersRow();
            ImGuiListClipper clipper;clipper.Begin(static_cast<int>(packets.size()));
            while(clipper.Step())for(int i=clipper.DisplayStart;i<clipper.DisplayEnd;++i) {
                const auto& r=packets[i];ImGui::TableNextRow();ImGui::TableSetColumnIndex(0);
                char label[64];std::snprintf(label,sizeof(label),"%.3f##%d",r.time,i);
                if(ImGui::Selectable(label,selected==i,ImGuiSelectableFlags_SpanAllColumns))selected=i;
                ImGui::TableSetColumnIndex(1);ImGui::Text("%zu",r.packet.payload.size());
                ImGui::TableSetColumnIndex(2);ImGui::Text("4/%d",4+r.packet.coding_rate);
                ImGui::TableSetColumnIndex(3);ImGui::TextUnformatted(r.packet.ldro?"开启":"关闭");
                ImGui::TableSetColumnIndex(4);ImGui::Text("%04X",r.packet.payload_crc);
                ImGui::TableSetColumnIndex(5);ImGui::Text("%.1f dB",r.packet.snr_db);
                ImGui::TableSetColumnIndex(6);ImGui::TextUnformatted(ascii(r.packet.payload,38).c_str());
            }
            ImGui::EndTable();
        }
        ImGui::Separator();
        if(selected>=0 && selected<static_cast<int>(packets.size())) {
            const auto& r=packets[selected];ImGui::Text("选中包  %.3f 秒  |  IQ %s  |  %zu 字节  |  SNR %.1f dB",r.time,
                    r.packet.inverted?"反相":"原始",r.packet.payload.size(),r.packet.snr_db);
            auto preview=hex(r.packet.payload,160);
            ImGui::BeginChild("payload",ImVec2(-1,70),ImGuiChildFlags_Borders);
            ImGui::TextWrapped("%s",preview.c_str());ImGui::EndChild();
        } else {
            ImGui::TextDisabled("未选中数据包");
            ImGui::Dummy(ImVec2(0,66));
        }
        ImGui::TextUnformatted("保存目录");
        ImGui::SetNextItemWidth(-104);
        if(ImGui::InputText("##export",export_path,sizeof(export_path))) export_source=settings.path;
        ImGui::SameLine();
#ifdef _WIN32
        if(ImGui::Button("选择...",ImVec2(90,0))) {
            if(browse_directory(export_path,sizeof(export_path))) export_source=settings.path;
        }
#endif
        auto do_export=[&](int only) {
            ui_error.clear();ui_notice.clear();
            if(!export_path[0]) {ui_error="请选择保存目录";return;}
            try {
                const auto folder=fs::absolute(fs::u8path(export_path));
                if(export_packets(packets,folder,only,ui_error))
                    ui_notice="已导出 "+std::to_string(only<0 ? packets.size() : 1)+" 个数据包到 "+folder.u8string();
            } catch(const std::exception& ex) { ui_error=ex.what(); }
        };
        ImGui::BeginDisabled(packets.empty());
        if(ImGui::Button("导出全部",ImVec2(116,31)))do_export(-1);
        ImGui::EndDisabled();ImGui::SameLine();
        ImGui::BeginDisabled(selected<0 || selected>=static_cast<int>(packets.size()));
        if(ImGui::Button("导出选中",ImVec2(116,31)))do_export(selected);
        ImGui::EndDisabled();
        ImGui::EndChild();
         ImGui::TableSetColumnIndex(1);
         ImGui::BeginChild("business_workspace",ImVec2(0,0),false);
         ImGui::Text("业务文件  %zu",business_files.size());ImGui::SameLine();
         ImGui::TextColored(business_persisted?ImVec4(.42f,.84f,.63f,1):ImVec4(.85f,.72f,.38f,1),"%s",business_persisted?"动态落盘":"仅内存");
         ImGui::TextDisabled("路径留空时只保存在内存；设置后已有和后续文件均落盘");
         ImGui::SetNextItemWidth(-128);
         const bool enter_business_path=ImGui::InputTextWithHint("##business_path","业务文件目录（可留空）",business_path,sizeof(business_path),ImGuiInputTextFlags_EnterReturnsTrue);
         ImGui::SameLine();
 #ifdef _WIN32
         if(ImGui::Button("选择",ImVec2(52,0)) && browse_directory(business_path,sizeof(business_path))) {
             try { state.business.set_output_directory(fs::absolute(fs::u8path(business_path))); ui_notice="业务文件目录已应用"; } catch(const std::exception& ex) {ui_error=ex.what();}
         }
 #endif
         if(enter_business_path) {
             try { state.business.set_output_directory(business_path[0]?fs::absolute(fs::u8path(business_path)):fs::path{}); ui_notice=business_path[0]?"业务文件目录已应用":"业务文件改为仅内存"; }
             catch(const std::exception& ex) {ui_error=ex.what();}
         }
         if(ImGui::SmallButton("应用路径")) {
              try { state.business.set_output_directory(business_path[0]?fs::absolute(fs::u8path(business_path)):fs::path{}); ui_notice=business_path[0]?"业务文件目录已应用":"业务文件改为仅内存"; } catch(const std::exception& ex) {ui_error=ex.what();}
          }
          const bool selected_has_preview=selected_business>=0 && selected_business<static_cast<int>(business_files.size()) && business_files[selected_business].preview.has_value();
          const float detail_space=selected_has_preview?330.f:150.f;
          const float business_height=std::max(100.f,ImGui::GetContentRegionAvail().y-detail_space);
         if(ImGui::BeginTable("business_files",4,ImGuiTableFlags_RowBg|ImGuiTableFlags_BordersInnerH|ImGuiTableFlags_ScrollY|ImGuiTableFlags_Resizable,ImVec2(-1,business_height))) {
             ImGui::TableSetupColumn("文件名");ImGui::TableSetupColumn("字节",ImGuiTableColumnFlags_WidthFixed,54.f);ImGui::TableSetupColumn("次数",ImGuiTableColumnFlags_WidthFixed,45.f);ImGui::TableSetupColumn("状态",ImGuiTableColumnFlags_WidthFixed,54.f);ImGui::TableHeadersRow();
             ImGuiListClipper business_clipper;business_clipper.Begin(static_cast<int>(business_files.size()));
             while(business_clipper.Step()) for(int i=business_clipper.DisplayStart;i<business_clipper.DisplayEnd;++i) {
                 const auto& f=business_files[i];ImGui::TableNextRow();ImGui::TableSetColumnIndex(0);
                 const std::string label=f.name+"##business_file_"+std::to_string(i);if(ImGui::Selectable(label.c_str(),selected_business==i,ImGuiSelectableFlags_SpanAllColumns)) { selected_business=i; release_business_texture(); }
                 ImGui::TableSetColumnIndex(1);ImGui::Text("%zu",f.data.size());ImGui::TableSetColumnIndex(2);ImGui::Text("%llu",static_cast<unsigned long long>(f.receptions));ImGui::TableSetColumnIndex(3);ImGui::TextUnformatted(f.crc_valid?"CRC OK":"异常");
             }
             ImGui::EndTable();
         }
         if(selected_business>=0 && selected_business<static_cast<int>(business_files.size())) {
             const auto& f=business_files[selected_business];ImGui::TextWrapped("%s",f.name.c_str());ImGui::Text("ID %08X | %u 段 | %.3f—%.3f 秒",f.id,unsigned(f.segment_count),f.first_time,f.last_time);
             if(f.product) ImGui::Text("产品 %s | 来源 %s | 时间 %s",f.product->product.c_str(),f.product->source.c_str(),f.product->timestamp_bcd.c_str());
             if(f.preview) {
                  ImGui::Text("推断栅格 %u × %u | 原始值 %u—%u | 相对伪彩色",unsigned(f.preview->width),unsigned(f.preview->height),unsigned(f.preview->minimum),unsigned(f.preview->maximum));
                  if(business_texture_id!=f.id) {
                      release_business_texture();glGenTextures(1,&business_texture);glBindTexture(GL_TEXTURE_2D,business_texture);
                      glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
                      glPixelStorei(GL_UNPACK_ALIGNMENT,1);glTexImage2D(GL_TEXTURE_2D,0,GL_RGB,f.preview->width,f.preview->height,0,GL_RGB,GL_UNSIGNED_BYTE,f.preview->rgb.data());
                      business_texture_id=f.id;
                  }
                  const float scale=std::min(ImGui::GetContentRegionAvail().x/f.preview->width,190.f/f.preview->height);
                  ImGui::Image(static_cast<ImTextureID>(business_texture),ImVec2(f.preview->width*scale,f.preview->height*scale));
              } else release_business_texture();
              ImGui::BeginChild("business_preview",ImVec2(-1,68),ImGuiChildFlags_Borders);ImGui::TextWrapped("ASCII: %s\nHEX: %s",ascii(f.data,100).c_str(),hex(f.data,64).c_str());ImGui::EndChild();
         } else ImGui::TextDisabled("选择文件查看产品头、时间和内容预览");
         ImGui::EndChild();ImGui::EndTable();
          }
         if(!ui_notice.empty()) {ImGui::SameLine();ImGui::TextColored(ImVec4(.42f,.84f,.63f,1),"%s",ui_notice.c_str());}
        ImGui::End();ImGui::Render();
        int width,height;glfwGetFramebufferSize(window,&width,&height);
        glViewport(0,0,width,height);glClearColor(.09f,.105f,.11f,1);glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());glfwSwapBuffers(window);
    }
    state.stop=true;if(state.worker.joinable())state.worker.join();
    release_business_texture();
    ImGui_ImplOpenGL3_Shutdown();ImGui_ImplGlfw_Shutdown();ImGui::DestroyContext();
    glfwDestroyWindow(window);glfwTerminate();
}
}
int main(int argc,char** argv) {
    if(argc>1 && argv[1][0]=='-')return cli(argc,argv);
    gui(argc,argv);return 0;
}
