// The recompiled game code is built on the player's PC, so a release carries none of it: xbe_recomp translates each
// xbe of GameInfo::images to C++, clang compiles that and lld links it into <exe>.dll beside the executables, all from
// the compiler folder. The first start does this behind a progress window. Finished objects are kept, so a closed window
// or a crash loses only the files in progress and the next start carries on.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <xinput.h>
#else
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include <SDL3/SDL.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <string_view>
#include <thread>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "app/utf8.h"
#include "core/input.h"
#include "core/log.h"
#include "hook_exports.h"
#include "image_symbols.h"
#include "kernel/disc.h"
#include "xbe/xbe.h"

extern const char kImageSha1[];  // the xbe build.bat recompiled into this executable, written by CMake

namespace dispatch {
bool Load(const std::filesystem::path& dll);  // cpu/dispatch.cpp
}

namespace app {

#ifndef _WIN32
// A dialog from the window backend (app/main.cpp), true for OK or Yes. It is weak so this file stands without one;
// then the text goes to the terminal.
bool PlatformMessageBox(const wchar_t* title, const wchar_t* text, bool yes_no, bool error) __attribute__((weak));
#endif

namespace {

namespace fs = std::filesystem;

// an executable and the xbe recompiled into it, from GameInfo::images, with the config that names that xbe
struct Image {
    std::wstring exe;
    std::string xbe;
    fs::path config;
};

#ifdef _WIN32
// as CMakePresets.json and CMakeLists.txt compile it for build.bat
constexpr wchar_t kClangFlags[] =
    L"-target x86_64-pc-windows-msvc -fms-compatibility-version=19.40 -std=c++20 -O2 -march=x86-64-v2 "
    L"-fno-strict-aliasing -DNDEBUG -DX86_GAME_CODE -nostdinc -nostdinc++ -w";
constexpr wchar_t kLinkFlags[] = L"/dll /noentry /nodefaultlib /machine:x64 /opt:noicf";
constexpr wchar_t kExeExt[] = L".exe";   // the executable and the code beside it, as GameInfo::images names the executable
constexpr wchar_t kCodeExt[] = L".dll";
constexpr char kObject[] = ".obj";
#else
// As the Windows build has it, without a C library (the compiler folder's freestanding headers stand in): what the code
// calls, from the math functions to x86_*, resolves against the executable (linked with -rdynamic) when it is loaded.
// The MSVC compatibility flags are left out, the target being Linux.
constexpr const char* kClangFlags[] = {"-std=c++20",       "-O2",       "-march=x86-64-v2", "-fno-strict-aliasing",
                                       "-fPIC",            "-DNDEBUG",  "-DX86_GAME_CODE",  "-nostdinc",
                                       "-nostdinc++",      "-w"};
constexpr wchar_t kExeExt[] = L"";
constexpr wchar_t kCodeExt[] = L".so";
constexpr char kObject[] = ".o";
#endif
constexpr uint64_t kJobMemory = 512ull << 20;  // a compiler's peak on the biggest file is about half of this
constexpr uint64_t kDiskNeeded = 1ull << 30;    // both images' sources, objects and DLLs, with room to spare

// the window's colours
#ifdef _WIN32
constexpr COLORREF kBackground = RGB(10, 11, 10);
constexpr COLORREF kText = RGB(227, 232, 219);
constexpr COLORREF kDim = RGB(145, 153, 138);
constexpr COLORREF kBarEmpty = RGB(28, 33, 26);
constexpr COLORREF kBarFull = RGB(145, 158, 130);
#else
struct Color {
    uint8_t r, g, b;
};
constexpr Color kBackground{10, 11, 10};
constexpr Color kText{227, 232, 219};
constexpr Color kDim{145, 153, 138};
constexpr Color kBarEmpty{28, 33, 26};
constexpr Color kBarFull{145, 158, 130};
#endif

enum class Stage { Translating, Compiling, Linking, Ready };

// written by the build thread, read by the window
struct Progress {
    std::atomic<Stage> stage{Stage::Translating};
    std::atomic<uint64_t> bytes_done{0};
    std::atomic<uint64_t> bytes_total{0};
    std::atomic<uint32_t> files_done{0};
    std::atomic<uint32_t> files_total{0};
    std::atomic<uint32_t> first_wave{1};  // files compiled before the time left is worth showing
    std::atomic<int64_t> compile_start{0};  // steady clock ms
    std::atomic<bool> cancel{false};
};

Progress g_progress;
std::wstring g_failure;  // the step that failed, written by the build thread before it ends
#ifdef _WIN32
HWND g_window = nullptr;
#else
SDL_Window* g_window = nullptr;
#endif
bool g_start = false;  // the player picked Start once the game was ready
bool g_delete_compiler = false;  // ticked on the ready page
uint64_t g_compiler_bytes = 0;
#ifdef _WIN32
constexpr UINT kBuildDone = WM_APP + 1;
#endif

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

fs::path CompilerDir() { return ExeDir() / "compiler"; }

uint32_t EntryOf(const std::vector<uint8_t>& xbe) {
    xbe::Image image;
    std::string error;
    return image.Parse(xbe, error) ? image.entry : 0;
}

// the config in compiler\config whose [xbe] path is this xbe; an included one has no path. Releases of one xbe each
// have a config, told apart by the entry point xbe_symbols wrote into it.
fs::path ConfigFor(const std::string& xbe, const std::vector<uint8_t>& data = {}) {
    uint32_t entry = data.empty() ? 0 : EntryOf(data);
    fs::path first;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(CompilerDir() / "config", ec)) {
        try {
            toml::table t = toml::parse_file(e.path().string());
            if (fs::path(t["xbe"]["path"].value_or(std::string())).filename() != xbe) continue;
            if (entry && t["xbe"]["entry"].value_or(int64_t(0)) == entry) return e.path();
            if (first.empty()) first = e.path();
        } catch (const toml::parse_error&) {
        }
    }
    return first;
}

std::vector<Image> Images() {
    std::vector<Image> images;
    for (auto& [xbe, exe] : kGame.images) {
        std::string name = exe;
        images.push_back({std::wstring(name.begin(), name.end()), xbe, ConfigFor(xbe)});
    }
    return images;
}

fs::path WorkDir(const Image& image) { return CompilerDir() / "work" / image.exe; }
fs::path CodeDll(const Image& image) { return ExeDir() / (image.exe + kCodeExt); }
fs::path StampFile(const Image& image) { return WorkDir(image) / "built.txt"; }
#ifdef _WIN32
std::wstring Quote(const fs::path& path) { return L"\"" + path.wstring() + L"\""; }
#endif
fs::path CompileLog() { return ExeDir() / "logs" / "compile.log"; }

// keeps the failed step for the message the player sees; false, to return
bool RecordFailure(const std::wstring& what) {
    g_failure = what;
    LOGE("Game code: %ls", what.c_str());
    return false;
}

// an image to build, with what its finished DLL is stamped with
struct Target {
    const Image* image = nullptr;
    std::vector<uint8_t> xbe;
    std::string stamp;
};

// a DLL serves the executable it was linked against and the xbe it was translated from
bool StampFor(const Image& image, const std::vector<uint8_t>& xbe, std::string& stamp) {
    fs::path path = ExeDir() / (image.exe + kExeExt);
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA exe{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &exe)) return false;
    uint64_t size = (uint64_t(exe.nFileSizeHigh) << 32) | exe.nFileSizeLow;
    uint64_t time = (uint64_t(exe.ftLastWriteTime.dwHighDateTime) << 32) | exe.ftLastWriteTime.dwLowDateTime;
#else
    struct stat exe{};
    if (stat(path.c_str(), &exe) != 0) return false;
    uint64_t size = uint64_t(exe.st_size);
    uint64_t time = uint64_t(exe.st_mtim.tv_sec) * 1000000000ull + uint64_t(exe.st_mtim.tv_nsec);
#endif
    stamp = std::to_string(size) + " " + std::to_string(time) + " " + Sha1(xbe);
    return true;
}

// build.bat's DLL has no stamp: it is current when newer than the executable it was linked against and the game is
// the release it was built from
bool Current(const Target& target) {
    std::error_code ec;
    fs::file_time_type built = fs::last_write_time(CodeDll(*target.image), ec);
    if (ec) return false;
    std::ifstream f(StampFile(*target.image));
    bool built_release = target.image->xbe != IMAGE_XBE || Sha1(target.xbe) == kImageSha1;
    if (!f) return built_release && built > fs::last_write_time(ExeDir() / (target.image->exe + kExeExt), ec);
    std::string line;
    return std::getline(f, line) && line == target.stamp;
}

// an image's xbe from the game in assets: the extracted file, else the mounted disc image
bool ReadXbe(const GameFiles& game, const char* name, std::vector<uint8_t>& out) {
    if (std::string_view(name) == IMAGE_XBE) {
        out = game.xbe;
        return true;
    }
    std::ifstream f(game.dir / name, std::ios::binary);
    if (f) {
        out.assign(std::istreambuf_iterator<char>(f), {});
        return true;
    }
    const kernel::Disc* disc = kernel::MountedDisc();
    return disc && disc->Load(name, out);
}

std::vector<Target> StaleTargets(const GameFiles& game, std::vector<Image>& images) {
    std::vector<Target> stale;
    for (Image& image : images) {
        Target target{&image};
        if (!ReadXbe(game, image.xbe.c_str(), target.xbe)) {
            LOGR("Game code: no %s in the game files, %ls is not built", image.xbe.c_str(), image.exe.c_str());
            continue;
        }
        image.config = ConfigFor(image.xbe, target.xbe);
        if (!StampFor(image, target.xbe, target.stamp) || Current(target)) continue;
        stale.push_back(std::move(target));
    }
    return stale;
}

// a source to compile and the object it makes
struct Job {
    fs::path source;
    fs::path object;
    uint64_t bytes = 0;
};

uint32_t PartitionCount(const Image& image) {
    try {
        toml::table t = toml::parse_file(image.config.string());
        return uint32_t(t["xbe"]["partitions"].value_or(int64_t(0)));
    } catch (const toml::parse_error&) {
        return 0;
    }
}

#ifdef _WIN32
fs::path CompilerExe() { return CompilerDir() / "clang.exe"; }
#else
// a tool from the compiler folder, else the first of the names found on PATH; empty when there is none
fs::path FindTool(std::initializer_list<const char*> names, bool search_path) {
    std::error_code ec;
    for (const char* name : names)
        if (fs::exists(CompilerDir() / name, ec)) return CompilerDir() / name;
    const char* path = search_path ? std::getenv("PATH") : nullptr;
    for (std::string_view rest = path ? path : ""; !rest.empty();) {
        size_t colon = rest.find(':');
        std::string dir(rest.substr(0, colon));
        rest = colon == std::string_view::npos ? std::string_view() : rest.substr(colon + 1);
        for (const char* name : names) {
            fs::path candidate = fs::path(dir.empty() ? "." : dir) / name;
            if (fs::is_regular_file(candidate, ec) && access(candidate.c_str(), X_OK) == 0) return candidate;
        }
    }
    return {};
}

// clang from the compiler folder, else the system's: it compiles and, with -shared, links
fs::path CompilerExe() { return FindTool({"clang++", "clang"}, true); }
fs::path TranslatorExe() { return FindTool({"xbe_recomp"}, false); }
#endif

// the newest of what every object of an image is built from besides its own source
fs::file_time_type SharedInputsTime(const Image& image) {
    std::error_code ec;
    fs::file_time_type newest = fs::last_write_time(WorkDir(image) / "x86_recomp_shared.h", ec);
    newest = std::max(newest, fs::last_write_time(CompilerExe(), ec));
    for (auto& e : fs::recursive_directory_iterator(CompilerDir() / "include", ec))
        newest = std::max(newest, e.last_write_time(ec));
    return newest;
}

// the image's sources whose object is missing or older than what it is built from
void AddJobs(const Image& image, std::vector<Job>& jobs) {
    fs::path work = WorkDir(image);
    std::vector<std::string> names{"x86_func_mapping"};
    for (uint32_t i = 0; i < PartitionCount(image); i++) names.push_back("x86_recomp." + std::to_string(i));
    fs::file_time_type shared = SharedInputsTime(image);
    for (const std::string& name : names) {
        Job job{work / (name + ".cpp"), work / (name + kObject)};
        std::error_code ec;
        job.bytes = fs::file_size(job.source, ec);
        fs::file_time_type built = fs::last_write_time(job.object, ec);
        if (!ec && built > shared && built > fs::last_write_time(job.source, ec)) continue;
        jobs.push_back(std::move(job));
    }
}

// compilers that run at once: one a logical processor, as many as the free memory holds
#ifdef _WIN32
size_t Slots() {
    MEMORYSTATUSEX mem{sizeof(mem)};
    GlobalMemoryStatusEx(&mem);
    size_t by_memory = size_t(mem.ullAvailPhys / kJobMemory);
    size_t by_cpu = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return std::clamp<size_t>(std::min(by_memory, by_cpu), 1, MAXIMUM_WAIT_OBJECTS);
}
#else
size_t Slots() {
    uint64_t available = 0;
    std::ifstream meminfo("/proc/meminfo");
    for (std::string line; std::getline(meminfo, line);) {
        unsigned long long kb = 0;
        if (std::sscanf(line.c_str(), "MemAvailable: %llu kB", &kb) == 1) {
            available = uint64_t(kb) << 10;
            break;
        }
    }
    cpu_set_t set;
    size_t by_cpu = sched_getaffinity(0, sizeof(set), &set) == 0 ? size_t(CPU_COUNT(&set)) : size_t(sysconf(_SC_NPROCESSORS_ONLN));
    size_t by_memory = available ? size_t(available / kJobMemory) : by_cpu;  // unreadable: the processors decide
    return std::clamp<size_t>(std::min(by_memory, by_cpu), 1, 64);
}
#endif

#ifdef _WIN32
// starts and waits on the build's processes; closing the job, or this process ending, ends them all
class Processes {
public:
    Processes() {
        job_ = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
        limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limit, sizeof(limit));
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
        DWORD attributes = FILE_ATTRIBUTE_NORMAL;
        log_ = CreateFileW(CompileLog().c_str(), FILE_APPEND_DATA, share, &inherit, CREATE_ALWAYS, attributes, nullptr);
    }
    ~Processes() {
        CloseHandle(job_);
        if (log_ != INVALID_HANDLE_VALUE) CloseHandle(log_);
    }

    // null when it did not start; its output goes to logs\compile.log
    HANDLE Start(std::wstring command, const fs::path& dir) {
        STARTUPINFOW si{sizeof(si)};
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = log_;
        si.hStdError = log_;
        PROCESS_INFORMATION pi{};
        DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS;
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, flags, nullptr, dir.c_str(), &si, &pi)) {
            LOGE("game code: could not start %ls (%lu)", command.c_str(), GetLastError());
            return nullptr;
        }
        AssignProcessToJobObject(job_, pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        return pi.hProcess;
    }

    // closes the process; 0 when it exited cleanly
    static DWORD ExitCode(HANDLE process) {
        DWORD code = 1;
        GetExitCodeProcess(process, &code);
        CloseHandle(process);
        return code;
    }
    static bool Succeeded(HANDLE process) { return ExitCode(process) == 0; }

    // false when cancelled, which ends every process of the build
    bool WaitAll(std::vector<HANDLE>& processes) {
        while (WaitForMultipleObjects(DWORD(processes.size()), processes.data(), TRUE, 250) == WAIT_TIMEOUT)
            if (g_progress.cancel) return Cancel();
        return true;
    }

    bool Cancel() {
        TerminateJobObject(job_, 1);
        return false;
    }

private:
    HANDLE job_ = nullptr;
    HANDLE log_ = INVALID_HANDLE_VALUE;
};

// xbe_recomp writes each image's C++ into its work folder, the images side by side
bool Translate(std::vector<Target>& targets, Processes& run) {
    std::vector<HANDLE> processes;
    for (Target& target : targets) {
        fs::path work = WorkDir(*target.image);
        fs::path xbe = work / target.image->xbe;
        std::ofstream(xbe, std::ios::binary).write(reinterpret_cast<const char*>(target.xbe.data()), target.xbe.size());
        std::wstring command = Quote(CompilerDir() / "xbe_recomp.exe") + L" " + Quote(target.image->config);
        command += L" " + Quote(xbe) + L" " + Quote(work) + L" --xdk " + Quote(CompilerDir() / "xdk");
        HANDLE process = run.Start(command, work);
        if (!process) return RecordFailure(L"xbe_recomp.exe could not be started.");
        processes.push_back(process);
    }
    if (!run.WaitAll(processes)) return false;
    bool ok = true;
    constexpr DWORD kDllNotFound = 0xC0000135;  // STATUS_DLL_NOT_FOUND, the process never started
    const wchar_t* missing_runtime = L"xbe_recomp.exe needs msvcp140.dll and vcruntime140.dll beside it in the compiler folder. Extract the whole release again, then start the game.";
    for (size_t i = 0; i < processes.size(); i++) {
        DWORD code = Processes::ExitCode(processes[i]);
        const std::string& xbe = targets[i].image->xbe;
        if (code == kDllNotFound) ok = RecordFailure(missing_runtime);
        else if (code) ok = RecordFailure(L"Translating " + std::wstring(xbe.begin(), xbe.end()) + L" failed.");
    }
    return ok;
}

std::wstring CompileCommand(const Job& job) {
    fs::path include = CompilerDir() / "include";
    std::wstring command = Quote(CompilerDir() / "clang.exe") + L" " + kClangFlags;
    command += L" -isystem " + Quote(include / "freestanding") + L" -I" + Quote(include) + L" -c ";
    return command + job.source.filename().wstring() + L" -o " + job.object.filename().wstring() + L".tmp";
}

// an object is written beside its final name and moved there once whole
bool FinishJob(const Job& job, HANDLE process) {
    std::wstring name = job.source.parent_path().filename().wstring() + L"\\" + job.source.filename().wstring();
    if (!Processes::Succeeded(process)) return RecordFailure(L"Compiling " + name + L" failed.");
    fs::path temp = job.object;
    temp += ".tmp";
    std::error_code ec;
    fs::rename(temp, job.object, ec);
    if (ec) return RecordFailure(L"Saving the compiled " + name + L" failed.");
    g_progress.bytes_done += job.bytes;
    g_progress.files_done++;
    return true;
}

// the biggest files first, as many at once as Slots allows
bool Compile(std::vector<Job>& jobs, Processes& run) {
    std::sort(jobs.begin(), jobs.end(), [](const Job& a, const Job& b) { return a.bytes > b.bytes; });
    size_t slots = Slots();
    LOGR("Game code: compiling %zu files, %zu at a time", jobs.size(), slots);
    for (const Job& job : jobs) g_progress.bytes_total += job.bytes;
    g_progress.files_total = uint32_t(jobs.size());
    g_progress.first_wave = uint32_t(std::min(slots, jobs.size()));
    g_progress.compile_start = NowMs();
    g_progress.stage = Stage::Compiling;

    std::vector<HANDLE> running;
    std::vector<const Job*> running_jobs;
    size_t next = 0;
    while (next < jobs.size() || !running.empty()) {
        for (; running.size() < slots && next < jobs.size(); next++) {
            HANDLE process = run.Start(CompileCommand(jobs[next]), jobs[next].source.parent_path());
            if (!process) {
                RecordFailure(L"clang.exe could not be started.");
                return run.Cancel();
            }
            running.push_back(process);
            running_jobs.push_back(&jobs[next]);
        }
        DWORD wait = WaitForMultipleObjects(DWORD(running.size()), running.data(), FALSE, 250);
        if (g_progress.cancel) return run.Cancel();
        if (wait == WAIT_TIMEOUT) continue;
        size_t done = wait - WAIT_OBJECT_0;
        if (done >= running.size()) {
            RecordFailure(L"Waiting on the compilers failed.");
            return run.Cancel();
        }
        if (!FinishJob(*running_jobs[done], running[done])) return run.Cancel();
        running.erase(running.begin() + done);
        running_jobs.erase(running_jobs.begin() + done);
    }
    return true;
}

// lld links the objects against the executable's exports into the DLL, then the stamp says what it was built from
bool Link(const Target& target, Processes& run) {
    const Image& image = *target.image;
    fs::path work = WorkDir(image);
    std::wstring command = Quote(CompilerDir() / "lld-link.exe") + L" " + kLinkFlags + L" /def:exports.def";
    command += L" /implib:code.lib /out:" + Quote(CodeDll(image));
    command += L" " + Quote(CompilerDir() / (image.exe + L".lib")) + L" x86_func_mapping.obj";
    for (uint32_t i = 0; i < PartitionCount(image); i++) command += L" x86_recomp." + std::to_wstring(i) + L".obj";
    std::wstring dll = CodeDll(image).filename().wstring();
    std::vector<HANDLE> process{run.Start(command, work)};
    if (!process[0]) return RecordFailure(L"lld-link.exe could not be started.");
    if (!run.WaitAll(process)) return false;
    if (!Processes::Succeeded(process[0])) {
        std::wstring hint = L" If the game is already running, close it, then start it again.";
        return RecordFailure(L"Linking " + dll + L" failed." + hint);
    }
    std::ofstream(StampFile(image)) << target.stamp << "\n";
    return true;
}

#else
// starts and waits on the build's processes, each in a group of its own so that what a compiler starts ends with it;
// their output goes to logs/compile.log
class Processes {
public:
    Processes() {
        log_ = open(CompileLog().c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
        null_ = open("/dev/null", O_RDONLY | O_CLOEXEC);
    }
    ~Processes() {
        Cancel();  // what is left when the build returns early
        if (log_ >= 0) close(log_);
        if (null_ >= 0) close(null_);
    }

    // -1 when it did not start; a program that cannot be run ends with 127
    pid_t Start(const std::vector<std::string>& command, const fs::path& dir) {
        std::vector<char*> argv;
        for (const std::string& arg : command) argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);
        std::string cwd = dir.string();
        pid_t pid = fork();
        if (pid == 0) {
            // only what a forked child of a threaded process may call
            setpgid(0, 0);
            prctl(PR_SET_PDEATHSIG, SIGKILL);
            setpriority(PRIO_PROCESS, 0, 10);  // below normal
            if (null_ >= 0) dup2(null_, 0);
            if (log_ >= 0) {
                dup2(log_, 1);
                dup2(log_, 2);
            }
            if (chdir(cwd.c_str()) == 0) execv(argv[0], argv.data());
            _exit(127);
        }
        if (pid < 0) {
            LOGE("game code: could not start %s (%s)", command[0].c_str(), std::strerror(errno));
            return -1;
        }
        setpgid(pid, pid);  // the child does it too, whichever runs first
        live_.push_back(pid);
        return pid;
    }

    // true once the process has ended, with its exit code (128 and the signal when one ended it)
    bool Reap(pid_t pid, int& code) {
        int status = 0;
        pid_t r;
        do r = waitpid(pid, &status, WNOHANG);
        while (r < 0 && errno == EINTR);
        if (r == 0) return false;
        code = r < 0 ? 1 : WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        live_.erase(std::remove(live_.begin(), live_.end(), pid), live_.end());
        return true;
    }

    // each one's exit code, in order, once all have ended; false when cancelled, which ends every process of the build
    bool WaitAll(const std::vector<pid_t>& processes, std::vector<int>& codes) {
        codes.assign(processes.size(), -1);
        for (size_t left = processes.size(); left;) {
            for (size_t i = 0; i < processes.size(); i++)
                if (codes[i] < 0 && Reap(processes[i], codes[i])) left--;
            if (g_progress.cancel) return Cancel();
            if (left) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return true;
    }

    bool Cancel() {
        for (pid_t pid : live_)
            if (kill(-pid, SIGKILL) != 0) kill(pid, SIGKILL);
        for (pid_t pid : live_) {
            int status = 0;
            waitpid(pid, &status, 0);
        }
        live_.clear();
        return false;
    }

private:
    int log_ = -1;
    int null_ = -1;
    std::vector<pid_t> live_;
};

// xbe_recomp writes each image's C++ into its work folder, the images side by side
bool Translate(std::vector<Target>& targets, Processes& run) {
    std::vector<pid_t> processes;
    for (Target& target : targets) {
        fs::path work = WorkDir(*target.image);
        fs::path xbe = work / target.image->xbe;
        std::ofstream(xbe, std::ios::binary).write(reinterpret_cast<const char*>(target.xbe.data()), std::streamsize(target.xbe.size()));
        std::vector<std::string> command{TranslatorExe().string(), target.image->config.string(), xbe.string(),
                                         work.string(),            "--xdk",                       (CompilerDir() / "xdk").string()};
        pid_t process = run.Start(command, work);
        if (process < 0) return RecordFailure(L"xbe_recomp could not be started.");
        processes.push_back(process);
    }
    std::vector<int> codes;
    if (!run.WaitAll(processes, codes)) return false;
    bool ok = true;
    for (size_t i = 0; i < processes.size(); i++) {
        const std::string& xbe = targets[i].image->xbe;
        if (codes[i] == 127)
            ok = RecordFailure(L"xbe_recomp could not be started. Extract the whole release again, then start the game.");
        else if (codes[i])
            ok = RecordFailure(L"Translating " + Wide(xbe) + L" failed.");
    }
    return ok;
}

std::vector<std::string> CompileCommand(const Job& job) {
    std::vector<std::string> command{CompilerExe().string()};
    for (const char* flag : kClangFlags) command.emplace_back(flag);
    fs::path include = CompilerDir() / "include";
    command.insert(command.end(), {"-isystem", (include / "freestanding").string(), "-I" + include.string()});
    command.insert(command.end(), {"-c", job.source.filename().string(), "-o", job.object.filename().string() + ".tmp"});
    return command;
}

// an object is written beside its final name and moved there once whole
bool FinishJob(const Job& job, int code) {
    std::wstring name = Wide(job.source.parent_path().filename().string()) + L"/" + Wide(job.source.filename().string());
    if (code != 0) return RecordFailure(L"Compiling " + name + L" failed.");
    fs::path temp = job.object;
    temp += ".tmp";
    std::error_code ec;
    fs::rename(temp, job.object, ec);
    if (ec) return RecordFailure(L"Saving the compiled " + name + L" failed.");
    g_progress.bytes_done += job.bytes;
    g_progress.files_done++;
    return true;
}

// the biggest files first, as many at once as Slots allows
bool Compile(std::vector<Job>& jobs, Processes& run) {
    std::sort(jobs.begin(), jobs.end(), [](const Job& a, const Job& b) { return a.bytes > b.bytes; });
    size_t slots = Slots();
    LOGR("Game code: compiling %zu files, %zu at a time", jobs.size(), slots);
    for (const Job& job : jobs) g_progress.bytes_total += job.bytes;
    g_progress.files_total = uint32_t(jobs.size());
    g_progress.first_wave = uint32_t(std::min(slots, jobs.size()));
    g_progress.compile_start = NowMs();
    g_progress.stage = Stage::Compiling;

    std::vector<std::pair<pid_t, const Job*>> running;
    size_t next = 0;
    while (next < jobs.size() || !running.empty()) {
        for (; running.size() < slots && next < jobs.size(); next++) {
            pid_t process = run.Start(CompileCommand(jobs[next]), jobs[next].source.parent_path());
            if (process < 0) {
                RecordFailure(L"The compiler could not be started.");
                return run.Cancel();
            }
            running.emplace_back(process, &jobs[next]);
        }
        bool finished = false;
        for (size_t i = 0; i < running.size();) {
            int code = 0;
            if (!run.Reap(running[i].first, code)) {
                i++;
                continue;
            }
            finished = true;
            if (code == 127) {
                RecordFailure(L"The compiler could not be started.");
                return run.Cancel();
            }
            if (!FinishJob(*running[i].second, code)) return run.Cancel();
            running.erase(running.begin() + std::ptrdiff_t(i));
        }
        if (g_progress.cancel) return run.Cancel();
        if (!finished) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return true;
}

// the objects linked into the shared object, then the stamp says what it was built from; its imports from the executable
// stay open until it is loaded
bool Link(const Target& target, Processes& run) {
    const Image& image = *target.image;
    fs::path work = WorkDir(image);
    std::vector<std::string> command{CompilerExe().string(), "-shared", "-fPIC", "-o", CodeDll(image).string(),
                                     std::string("x86_func_mapping") + kObject};
    for (uint32_t i = 0; i < PartitionCount(image); i++) command.push_back("x86_recomp." + std::to_string(i) + kObject);
    std::wstring dll = Wide(CodeDll(image).filename().string());
    pid_t process = run.Start(command, work);
    if (process < 0) return RecordFailure(L"The linker could not be started.");
    std::vector<int> codes;
    if (!run.WaitAll({process}, codes)) return false;
    if (codes[0] != 0) {
        std::wstring hint = L" If the game is already running, close it, then start it again.";
        return RecordFailure(L"Linking " + dll + L" failed." + hint);
    }
    std::ofstream(StampFile(image)) << target.stamp << "\n";
    return true;
}
#endif

bool Build(std::vector<Target>& targets) {
    Processes run;
    if (!Translate(targets, run)) return false;
    std::vector<Job> jobs;
    for (const Target& target : targets) AddJobs(*target.image, jobs);
    if (!Compile(jobs, run)) return false;
    g_progress.stage = Stage::Linking;
    for (const Target& target : targets)
        if (!Link(target, run)) return false;
    return true;
}

#ifdef _WIN32
// what stops a build before it starts, for the player to fix; empty when nothing does
std::wstring Blocker(const std::vector<Target>& targets) {
    for (const wchar_t* tool : {L"clang.exe", L"lld-link.exe", L"xbe_recomp.exe"}) {
        std::error_code ec;
        if (!fs::exists(CompilerDir() / tool, ec))
            return L"The compiler folder is missing files. Extract the whole release again, then start the game.";
    }
    for (const Target& target : targets) {
        if (target.image->config.empty())
            return L"The compiler folder is missing files. Extract the whole release again, then start the game.";
        std::error_code ec;
        fs::create_directories(WorkDir(*target.image), ec);
        if (ec)
            return L"The game's folder cannot be written to. Move it somewhere you can write to, such as Documents.";
    }
    ULARGE_INTEGER free{};
    if (GetDiskFreeSpaceExW(CompilerDir().c_str(), &free, nullptr, nullptr) && free.QuadPart < kDiskNeeded)
        return L"Preparing the game needs 1 GB of free space on the drive it is on.";
    return {};
}
#else
// what stops a build before it starts, for the player to fix; empty when nothing does
std::wstring Blocker(const std::vector<Target>& targets) {
    const wchar_t* incomplete = L"The compiler folder is missing files. Extract the whole release again, then start the game.";
    if (TranslatorExe().empty()) return incomplete;
    if (CompilerExe().empty())
        return L"The game's code is built with clang, which was not found. Install it (the clang package of the distribution), then start the game.";
    for (const Target& target : targets) {
        if (target.image->config.empty()) return incomplete;
        std::error_code ec;
        fs::create_directories(WorkDir(*target.image), ec);
        if (ec)
            return L"The game's folder cannot be written to. Move it somewhere you can write to, such as your home folder.";
    }
    struct statvfs disk{};
    if (statvfs(CompilerDir().c_str(), &disk) == 0 && uint64_t(disk.f_bavail) * disk.f_frsize < kDiskNeeded)
        return L"Preparing the game needs 1 GB of free space on the drive it is on.";
    return {};
}
#endif

std::wstring StageText() {
    switch (g_progress.stage.load()) {
        case Stage::Translating:
            return L"Translating the game's code";
        case Stage::Compiling:
            return L"Compiling the game's code, file " +
                   std::to_wstring(std::min(g_progress.files_done + 1, g_progress.files_total.load())) + L" of " +
                   std::to_wstring(g_progress.files_total);
        case Stage::Linking:
            return L"Linking the game's code";
        default:
            return L"Start the game now?";
    }
}

// from the rate the files compiled so far went at, once every compiler has finished one
std::wstring TimeLeftText() {
    if (g_progress.stage != Stage::Compiling) return {};
    uint64_t done = g_progress.bytes_done;
    if (g_progress.files_done < g_progress.first_wave || !done) return L"Working out the time left";
    double elapsed = double(NowMs() - g_progress.compile_start);
    double left = elapsed * double(g_progress.bytes_total - done) / double(done);
    int minutes = int(left / 60000.0 + 0.5);
    if (minutes < 1) return L"Less than a minute left";
    return L"About " + std::to_wstring(minutes) + (minutes == 1 ? L" minute left" : L" minutes left");
}

float Fraction() {
    switch (g_progress.stage.load()) {
        case Stage::Translating:
            return 0.0f;
        case Stage::Compiling:
            return g_progress.bytes_total ? float(g_progress.bytes_done) / float(g_progress.bytes_total) : 0.0f;
        default:
            return 1.0f;
    }
}

#ifdef _WIN32
void DrawLine(HDC dc, RECT row, const std::wstring& text, COLORREF color, UINT align) {
    SetTextColor(dc, color);
    DrawTextW(dc, text.c_str(), int(text.size()), &row, align | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
}

void FillBox(HDC dc, const RECT& box, COLORREF color) {
    HBRUSH brush = CreateSolidBrush(color);
    FillRect(dc, &box, brush);
    DeleteObject(brush);
}

// top to bottom: a heading, the stage, the bar, then the percentage and time left, or the buttons once ready
struct Layout {
    RECT heading;
    RECT stage;
    RECT bar;
    RECT bottom;
    RECT start;
    RECT exit;
    RECT delete_toggle;
};

Layout Arrange(const RECT& client, int unit) {
    Layout l;
    l.heading = {client.left + unit, client.top + unit, client.right - unit, client.top + unit * 3};
    l.stage = l.heading;
    OffsetRect(&l.stage, 0, unit * 2);
    l.bar = {l.stage.left, l.stage.bottom + unit / 2, l.stage.right, l.stage.bottom + unit / 2 + unit};
    l.bottom = {l.bar.left, l.bar.bottom + unit / 2, l.bar.right, l.bar.bottom + unit / 2 + unit * 2};
    l.exit = {l.bottom.right - unit * 8, l.bottom.top, l.bottom.right, l.bottom.bottom};
    l.start = {l.exit.left - unit * 9, l.bottom.top, l.exit.left - unit, l.bottom.bottom};
    l.delete_toggle = {l.bottom.left, l.bottom.top, l.start.left - unit, l.bottom.bottom};
    return l;
}

// the ready page's buttons, with the controller button that presses each
void PaintChoices(HDC dc, const Layout& l, int unit) {
    FillBox(dc, l.start, kBarFull);
    DrawLine(dc, l.start, L"Start (A)", kBackground, DT_CENTER);
    FillBox(dc, l.exit, kBarEmpty);
    DrawLine(dc, l.exit, L"Exit (B)", kText, DT_CENTER);
    int middle = (l.delete_toggle.top + l.delete_toggle.bottom) / 2;
    RECT box{l.delete_toggle.left, middle - unit / 2, l.delete_toggle.left + unit, middle + unit / 2};
    FillBox(dc, box, kBarEmpty);
    if (g_delete_compiler) InflateRect(&box, -unit / 4, -unit / 4);
    if (g_delete_compiler) FillBox(dc, box, kBarFull);
    RECT label = l.delete_toggle;
    label.left += unit * 3 / 2;
    std::wstring megabytes = std::to_wstring(g_compiler_bytes >> 20);
    DrawLine(dc, label, L"Delete the compiler files, " + megabytes + L" MB (X)", kText, DT_LEFT);
}

void Paint(HDC dc, const RECT& client, int unit) {
    Layout l = Arrange(client, unit);
    bool ready = g_progress.stage == Stage::Ready;
    FillBox(dc, client, kBackground);
    SetBkMode(dc, TRANSPARENT);
    const wchar_t* heading = ready ? L"The game is ready." : L"Preparing the game for this PC. This only happens once.";
    DrawLine(dc, l.heading, heading, kText, DT_LEFT);
    DrawLine(dc, l.stage, StageText(), kDim, DT_LEFT);
    FillBox(dc, l.bar, kBarEmpty);
    RECT filled = l.bar;
    filled.right = l.bar.left + LONG(float(l.bar.right - l.bar.left) * Fraction());
    FillBox(dc, filled, kBarFull);
    if (ready) {
        PaintChoices(dc, l, unit);
        return;
    }
    DrawLine(dc, l.bottom, std::to_wstring(int(Fraction() * 100.0f)) + L"%", kDim, DT_LEFT);
    DrawLine(dc, l.bottom, TimeLeftText(), kDim, DT_RIGHT);
}

int Unit(HWND hwnd) { return MulDiv(10, GetDpiForWindow(hwnd), 96); }

// painted off screen, then copied, so the bar does not flicker
void PaintWindow(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    RECT client;
    GetClientRect(hwnd, &client);
    HDC memory = CreateCompatibleDC(dc);
    HBITMAP bitmap = CreateCompatibleBitmap(dc, client.right, client.bottom);
    HGDIOBJ old_bitmap = SelectObject(memory, bitmap);
    HGDIOBJ old_font = SelectObject(memory, reinterpret_cast<HFONT>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)));
    Paint(memory, client, Unit(hwnd));
    BitBlt(dc, 0, 0, client.right, client.bottom, memory, 0, 0, SRCCOPY);
    SelectObject(memory, old_font);
    SelectObject(memory, old_bitmap);
    DeleteObject(bitmap);
    DeleteDC(memory);
    EndPaint(hwnd, &ps);
}
#else
// The window is drawn with SDL's renderer and its built-in font, which has ASCII only: the text here is English.
constexpr int kUnit = 16;                                        // the layout's step, in the window's points
constexpr int kTextScale = 2;                                    // the font is 8 pixels a glyph
constexpr int kGlyph = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE * kTextScale;
constexpr int kWidth = 58 * kUnit;
constexpr int kHeight = 13 * kUnit;

struct Rect {
    int x, y, w, h;
};

bool Contains(const Rect& r, float x, float y) { return x >= float(r.x) && x < float(r.x + r.w) && y >= float(r.y) && y < float(r.y + r.h); }

enum class Align { Left, Center, Right };

void DrawLine(SDL_Renderer* r, const Rect& row, const std::wstring& text, Color color, Align align) {
    std::string utf8 = Utf8(text);
    int width = int(utf8.size()) * kGlyph;
    int x = align == Align::Left ? row.x : align == Align::Right ? row.x + row.w - width : row.x + (row.w - width) / 2;
    int y = row.y + (row.h - kGlyph) / 2;
    float sx = 1, sy = 1;
    SDL_GetRenderScale(r, &sx, &sy);
    SDL_SetRenderDrawColor(r, color.r, color.g, color.b, 255);
    // the font is drawn at the renderer's scale: this call alone takes it up
    SDL_SetRenderScale(r, sx * kTextScale, sy * kTextScale);
    SDL_RenderDebugText(r, float(x) / kTextScale, float(y) / kTextScale, utf8.c_str());
    SDL_SetRenderScale(r, sx, sy);
}

void FillBox(SDL_Renderer* r, const Rect& box, Color color) {
    SDL_SetRenderDrawColor(r, color.r, color.g, color.b, 255);
    SDL_FRect f{float(box.x), float(box.y), float(box.w), float(box.h)};
    SDL_RenderFillRect(r, &f);
}

// top to bottom: a heading, the stage, the bar, then the percentage and time left, or the buttons once ready, with the
// delete box on a row of its own under them
struct Layout {
    Rect heading;
    Rect stage;
    Rect bar;
    Rect bottom;
    Rect start;
    Rect exit;
    Rect delete_toggle;
};

Layout Arrange() {
    const int u = kUnit, inner = kWidth - 2 * u;
    Layout l;
    l.heading = {u, u, inner, 2 * u};
    l.stage = {u, 3 * u, inner, 2 * u};
    l.bar = {u, 5 * u + u / 2, inner, u};
    l.bottom = {u, 7 * u, inner, 2 * u};
    l.exit = {kWidth - u - 10 * u, l.bottom.y, 10 * u, l.bottom.h};
    l.start = {l.exit.x - u - 11 * u, l.bottom.y, 11 * u, l.bottom.h};
    l.delete_toggle = {u, 9 * u + u / 2, inner, 2 * u};
    return l;
}

// the ready page's buttons, with the controller button that presses each
void PaintChoices(SDL_Renderer* r, const Layout& l) {
    FillBox(r, l.start, kBarFull);
    DrawLine(r, l.start, L"Start (A)", kBackground, Align::Center);
    FillBox(r, l.exit, kBarEmpty);
    DrawLine(r, l.exit, L"Exit (B)", kText, Align::Center);
    Rect box{l.delete_toggle.x, l.delete_toggle.y + (l.delete_toggle.h - kUnit) / 2, kUnit, kUnit};
    FillBox(r, box, kBarEmpty);
    if (g_delete_compiler) FillBox(r, {box.x + kUnit / 4, box.y + kUnit / 4, kUnit / 2, kUnit / 2}, kBarFull);
    Rect label = l.delete_toggle;
    label.x += kUnit * 3 / 2;
    label.w -= kUnit * 3 / 2;
    std::wstring megabytes = std::to_wstring(g_compiler_bytes >> 20);
    DrawLine(r, label, L"Delete the compiler files, " + megabytes + L" MB (X)", kText, Align::Left);
}

void Paint(SDL_Renderer* r) {
    Layout l = Arrange();
    bool ready = g_progress.stage == Stage::Ready;
    SDL_SetRenderDrawColor(r, kBackground.r, kBackground.g, kBackground.b, 255);
    SDL_RenderClear(r);
    const wchar_t* heading = ready ? L"The game is ready." : L"Preparing the game for this PC. This only happens once.";
    DrawLine(r, l.heading, heading, kText, Align::Left);
    DrawLine(r, l.stage, StageText(), kDim, Align::Left);
    FillBox(r, l.bar, kBarEmpty);
    Rect filled = l.bar;
    filled.w = int(float(l.bar.w) * Fraction());
    FillBox(r, filled, kBarFull);
    if (ready) {
        PaintChoices(r, l);
        return;
    }
    DrawLine(r, l.bottom, std::to_wstring(int(Fraction() * 100.0f)) + L"%", kDim, Align::Left);
    DrawLine(r, l.bottom, TimeLeftText(), kDim, Align::Right);
}
#endif

// what the compiler folder holds, shown beside the delete box
uint64_t CompilerBytes() {
    uint64_t bytes = 0;
    std::error_code ec;
    for (auto& e : fs::recursive_directory_iterator(CompilerDir(), ec))
        if (e.is_regular_file(ec)) bytes += e.file_size(ec);
    return bytes;
}

// the game runs from the DLLs alone; a later release brings the compiler again
void DeleteCompiler() {
    std::error_code ec;
    fs::remove_all(CompilerDir(), ec);
    if (ec) LOGE("Game code: deleting the compiler folder failed: %s", ec.message().c_str());
    else LOGR("Game code: compiler folder deleted");
}

#ifdef _WIN32
void CloseWindowWith(HWND hwnd, bool start) {
    g_start = start;
    if (g_progress.stage == Stage::Ready && g_delete_compiler) DeleteCompiler();
    DeleteObject(reinterpret_cast<HFONT>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)));
    DestroyWindow(hwnd);
}

// once ready: Start or Enter starts the game, Exit, Escape or the close button leaves, Space ticks the delete box
void OnClick(HWND hwnd, LPARAM lp) {
    if (g_progress.stage != Stage::Ready) return;
    RECT client;
    GetClientRect(hwnd, &client);
    Layout l = Arrange(client, Unit(hwnd));
    POINT at{short(LOWORD(lp)), short(HIWORD(lp))};
    if (PtInRect(&l.start, at)) CloseWindowWith(hwnd, true);
    else if (PtInRect(&l.exit, at)) CloseWindowWith(hwnd, false);
    else if (PtInRect(&l.delete_toggle, at)) g_delete_compiler = !g_delete_compiler;
}

// a controller's A starts, B leaves and X ticks the delete box, once ready; on the press, not the hold
void PollController(HWND hwnd) {
    static uint16_t held = 0;
    uint16_t now = input::HeldOnAnyController();
    uint16_t pressed = now & ~held;
    held = now;
    if (g_progress.stage != Stage::Ready) return;
    if (pressed & XINPUT_GAMEPAD_X) g_delete_compiler = !g_delete_compiler;
    if (pressed & XINPUT_GAMEPAD_A) CloseWindowWith(hwnd, true);
    else if (pressed & XINPUT_GAMEPAD_B) CloseWindowWith(hwnd, false);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    bool ready = g_progress.stage == Stage::Ready;
    switch (msg) {
        case WM_PAINT:
            PaintWindow(hwnd);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_TIMER:
            InvalidateRect(hwnd, nullptr, FALSE);
            PollController(hwnd);
            return 0;
        case WM_LBUTTONUP:
            OnClick(hwnd, lp);
            return 0;
        case WM_KEYDOWN:
            if (ready && wp == VK_SPACE) g_delete_compiler = !g_delete_compiler;
            if (ready && (wp == VK_RETURN || wp == VK_ESCAPE)) CloseWindowWith(hwnd, wp == VK_RETURN);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_CLOSE: {
            if (ready) {
                CloseWindowWith(hwnd, false);
                return 0;
            }
            const wchar_t* question = L"Stop preparing the game? What is done so far is kept, and the next start carries on.";
            if (MessageBoxW(hwnd, question, kGame.title, MB_YESNO | MB_ICONQUESTION) == IDYES) g_progress.cancel = true;
            return 0;
        }
        case kBuildDone:
            if (!wp) {
                CloseWindowWith(hwnd, false);  // failed or stopped; ready stays up for the player's pick
                return 0;
            }
            g_compiler_bytes = CompilerBytes();
            FlashWindow(hwnd, TRUE);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// centred on the primary monitor, sized for its DPI, in the message font
HWND OpenWindow() {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
    std::wstring class_name = std::wstring(kGame.name) + L"GameCode";
    wc.lpszClassName = class_name.c_str();
    RegisterClassExW(&wc);
    UINT dpi = GetDpiForSystem();
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r{0, 0, MulDiv(520, dpi, 96), MulDiv(130, dpi, 96)};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi);
    int w = r.right - r.left;
    int h = r.bottom - r.top;
    int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, kGame.title, style, x, y, w, h, nullptr, nullptr, inst, nullptr);
    NONCLIENTMETRICSW metrics{sizeof(metrics)};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, dpi);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, LONG_PTR(CreateFontIndirectW(&metrics.lfMessageFont)));
    SetTimer(hwnd, 1, 50, nullptr);  // the controller is read with each repaint
    ShowWindow(hwnd, SW_SHOW);
    return hwnd;
}
#else
SDL_Renderer* g_renderer = nullptr;
bool g_open = false;  // the loop below runs while the window is up

void Redraw() {
    float scale = SDL_GetWindowPixelDensity(g_window);  // sharp on a high density display, the layout in points
    if (scale <= 0.0f) scale = 1.0f;
    SDL_SetRenderScale(g_renderer, scale, scale);
    Paint(g_renderer);
    SDL_RenderPresent(g_renderer);
}

void CloseWindowWith(bool start) {
    g_start = start;
    if (g_progress.stage == Stage::Ready && g_delete_compiler) DeleteCompiler();
    g_open = false;
}

// once ready: Start or Enter starts the game, Exit, Escape or the close button leaves, Space ticks the delete box
void OnClick(float x, float y) {
    if (g_progress.stage != Stage::Ready) return;
    Layout l = Arrange();
    if (Contains(l.start, x, y)) CloseWindowWith(true);
    else if (Contains(l.exit, x, y)) CloseWindowWith(false);
    else if (Contains(l.delete_toggle, x, y)) g_delete_compiler = !g_delete_compiler;
}

// a controller's A starts, B leaves and X ticks the delete box, once ready; on the press, not the hold
void PollController() {
    constexpr uint16_t kA = 0x1000, kB = 0x2000, kX = 0x4000;  // as XINPUT_GAMEPAD_A, B and X
    static uint16_t held = 0;
    uint16_t now = input::HeldOnAnyController();
    uint16_t pressed = now & ~held;
    held = now;
    if (g_progress.stage != Stage::Ready) return;
    if (pressed & kX) g_delete_compiler = !g_delete_compiler;
    if (pressed & kA) CloseWindowWith(true);
    else if (pressed & kB) CloseWindowWith(false);
}

void OnCloseRequest() {
    if (g_progress.stage == Stage::Ready) {
        CloseWindowWith(false);
        return;
    }
    const wchar_t* question = L"Stop preparing the game? What is done so far is kept, and the next start carries on.";
    if (PlatformMessageBox && PlatformMessageBox(kGame.title, question, true, false)) g_progress.cancel = true;
}

void OnEvent(const SDL_Event& e) {
    bool ready = g_progress.stage == Stage::Ready;
    SDL_WindowID id = SDL_GetWindowID(g_window);
    switch (e.type) {
        case SDL_EVENT_QUIT:  // a signal: Stop, without the question
            if (ready) CloseWindowWith(false);
            else g_progress.cancel = true;
            break;
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            if (e.window.windowID == id) OnCloseRequest();
            break;
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (e.button.button == SDL_BUTTON_LEFT && e.button.windowID == id) OnClick(e.button.x, e.button.y);
            break;
        case SDL_EVENT_KEY_DOWN:
            if (e.key.repeat || !ready) break;
            if (e.key.key == SDLK_SPACE) g_delete_compiler = !g_delete_compiler;
            else if (e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER) CloseWindowWith(true);
            else if (e.key.key == SDLK_ESCAPE) CloseWindowWith(false);
            break;
        default:
            break;
    }
}

// centred on the primary display; its drawing needs no GPU
bool OpenWindow() {
    std::string title = Utf8(kGame.title);
    g_window = SDL_CreateWindow(title.c_str(), kWidth, kHeight, SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (g_window) {
        g_renderer = SDL_CreateRenderer(g_window, "software");
        if (!g_renderer) g_renderer = SDL_CreateRenderer(g_window, nullptr);
    }
    if (!g_window || !g_renderer) {
        LOGE("game code: no progress window: %s", SDL_GetError());
        SDL_DestroyWindow(g_window);
        g_window = nullptr;
        return false;
    }
    SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    SDL_ShowWindow(g_window);
    Redraw();
    return true;
}

void CloseWindow() {
    SDL_DestroyRenderer(g_renderer);
    SDL_DestroyWindow(g_window);
    g_renderer = nullptr;
    g_window = nullptr;
}
#endif

// the last lines of logs\compile.log, where a compiler's error is
std::wstring CompileLogTail() {
    constexpr size_t kTailBytes = 1500;
    std::ifstream f(CompileLog(), std::ios::binary | std::ios::ate);
    if (!f) return {};
    std::streamoff size = f.tellg();
    std::streamoff start = size > std::streamoff(kTailBytes) ? size - std::streamoff(kTailBytes) : 0;
    std::string tail(size_t(size - start), '\0');
    f.seekg(start);
    f.read(tail.data(), std::streamsize(tail.size()));
    if (start) tail.erase(0, tail.find('\n') + 1);  // from a whole line
#ifdef _WIN32
    int length = MultiByteToWideChar(CP_UTF8, 0, tail.data(), int(tail.size()), nullptr, 0);
    std::wstring text(size_t(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, tail.data(), int(tail.size()), text.data(), length);
    return text;
#else
    return Wide(tail);
#endif
}

#ifdef _WIN32
void ShowFailure() {
    std::wstring text = L"Preparing the game failed. " + g_failure;
    if (std::wstring tail = CompileLogTail(); !tail.empty()) text += L"\n\nThe last lines of the log:\n\n" + tail;
    text += L"\n\nThe full details are in logs\\compile.log.";
    MessageBoxW(nullptr, text.c_str(), kGame.title, MB_ICONERROR);
}

// the build on its own thread, the window on this one; false when it failed, the player stopped it, or chose Exit
bool BuildWithWindow(std::vector<Target>& targets) {
    if (std::wstring blocker = Blocker(targets); !blocker.empty()) {
        MessageBoxW(nullptr, blocker.c_str(), kGame.title, MB_ICONERROR);
        return false;
    }
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);  // no sleep while it works
    input::Init();
    g_window = OpenWindow();
    bool ok = false;
    std::thread worker([&] {
        ok = Build(targets);
        if (ok) g_progress.stage = Stage::Ready;
        PostMessageW(g_window, kBuildDone, ok, 0);
    });
    MSG msg;
    while (IsWindow(g_window) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    worker.join();
    SetThreadExecutionState(ES_CONTINUOUS);
    if (!ok && !g_progress.cancel) ShowFailure();
    return ok && g_start;
}
#else
// the window backend's dialog; without one the text goes to the terminal
void Message(const std::wstring& text, bool error) {
    if (PlatformMessageBox) PlatformMessageBox(kGame.title, text.c_str(), false, error);
    else std::fprintf(stderr, "\n%s\n%s\n", Utf8(kGame.title).c_str(), Utf8(text).c_str());
}

void ShowFailure() {
    std::wstring text = L"Preparing the game failed. " + g_failure;
    if (std::wstring tail = CompileLogTail(); !tail.empty()) text += L"\n\nThe last lines of the log:\n\n" + tail;
    text += L"\n\nThe full details are in logs/compile.log.";
    Message(text, true);
}

// the build on its own thread, the window on this one, which owns SDL's events; false when it failed, the player stopped
// it, or chose Exit
bool BuildWithWindow(std::vector<Target>& targets) {
    if (std::wstring blocker = Blocker(targets); !blocker.empty()) {
        Message(blocker, true);
        return false;
    }
    bool screensaver = SDL_ScreenSaverEnabled();
    SDL_DisableScreenSaver();  // no sleep while it works
    // closing this window asks first: no SDL_EVENT_QUIT with it, which would end the game's own loop later
    SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");
    input::PumpedElsewhere();  // the loop below takes the controllers' events too
    input::Init();
    bool ok = false, ran = false;
    if (OpenWindow()) {
        ran = true;
        std::atomic<bool> finished{false};
        std::thread worker([&] {
            ok = Build(targets);
            if (ok) g_progress.stage = Stage::Ready;
            finished = true;
            SDL_Event wake{};
            wake.type = SDL_EVENT_USER;
            SDL_PushEvent(&wake);  // the loop below waits on events
        });
        bool reported = false;
        for (g_open = true; g_open;) {
            SDL_Event e;
            // events, else every 50 ms: the repaint and the controller
            for (bool got = SDL_WaitEventTimeout(&e, 50); got; got = SDL_PollEvent(&e)) {
                input::HandleEvent(&e);
                OnEvent(e);
            }
            if (finished && !reported) {
                reported = true;
                if (!ok) g_open = false;  // failed or stopped; ready stays up for the player's pick
                else {
                    g_compiler_bytes = CompilerBytes();
                    SDL_FlashWindow(g_window, SDL_FLASH_UNTIL_FOCUSED);
                }
            }
            if (g_open) {
                PollController();
                Redraw();
            }
        }
        worker.join();
        CloseWindow();
        SDL_FlushEvent(SDL_EVENT_USER);
    } else {
        Message(L"The progress window could not be opened, see the log in the logs folder.", true);
    }
    SDL_ResetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE);
    if (screensaver) SDL_EnableScreenSaver();
    if (ran && !ok && !g_progress.cancel) ShowFailure();
    return ok && g_start;
}

#endif

}  // namespace

#ifdef _WIN32
bool PrepareGameCode(const GameFiles& game) {
    // one build at a time: a second copy of the game started meanwhile waits for it, then finds the DLL current
    std::wstring mutex_name = std::wstring(kGame.name) + L"-GameCode";
    HANDLE lock = CreateMutexW(nullptr, FALSE, mutex_name.c_str());
    WaitForSingleObject(lock, INFINITE);
    std::vector<Image> images = Images();
    std::vector<Target> stale = StaleTargets(game, images);
    for (const Target& target : stale) LOGR("Game code: building %ls.dll", target.image->exe.c_str());
    bool built = stale.empty() || BuildWithWindow(stale);
    ReleaseMutex(lock);
    CloseHandle(lock);
    if (!built) return false;
    for (const Image& image : images)
        if (image.xbe == IMAGE_XBE && dispatch::Load(CodeDll(image))) return true;
    MessageBoxW(nullptr, L"The game's code could not be loaded, see the log in the logs folder.", kGame.title,
                MB_ICONERROR);
    return false;
}
#else

// one build at a time across processes: a second copy of the game started meanwhile waits for it
static int LockBuild() {
    std::error_code ec;
    fs::path path = fs::temp_directory_path(ec) / (Utf8(kGame.name) + "-GameCode.lock");
    int fd = open(path.c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0666);
    if (fd >= 0)
        while (flock(fd, LOCK_EX) != 0 && errno == EINTR) {
        }
    return fd;
}

bool PrepareGameCode(const GameFiles& game) {
    int lock = LockBuild();
    std::vector<Image> images = Images();
    std::vector<Target> stale = StaleTargets(game, images);
    for (const Target& target : stale) LOGR("Game code: building %ls%ls", target.image->exe.c_str(), kCodeExt);
    bool built = stale.empty() || BuildWithWindow(stale);
    if (lock >= 0) close(lock);  // and the next copy goes on
    if (!built) return false;
    for (const Image& image : images)
        if (image.xbe == IMAGE_XBE && dispatch::Load(CodeDll(image))) return true;
    Message(L"The game's code could not be loaded, see the log in the logs folder.", true);
    return false;
}

#endif

}  // namespace app
