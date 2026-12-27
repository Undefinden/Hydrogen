#include "hydrogen/process.hpp"

#include <algorithm>
#include <atomic>
#include <system_error>
#include <thread>

#include "hydrogen/platform.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace hydrogen {

namespace fs = std::filesystem;

namespace {

constexpr std::size_t output_limit = std::size_t{256} << 20;

std::atomic<unsigned> next_id{0};

// Two output files no other run of this process shares.
std::pair<fs::path, fs::path> output_files(const fs::path& scratch) {
    std::error_code ec;
    const fs::path dir = scratch.empty() ? fs::temp_directory_path(ec) : scratch;
#ifdef _WIN32
    const unsigned pid = static_cast<unsigned>(GetCurrentProcessId());
#else
    const unsigned pid = static_cast<unsigned>(getpid());
#endif
    const std::string stem = "hydrogen-run-" + std::to_string(pid) + "-" + std::to_string(next_id.fetch_add(1));
    return {dir / (stem + ".out"), dir / (stem + ".err")};
}

std::expected<ProcessResult, Error> collect(ProcessResult r, const fs::path& out, const fs::path& err) {
    auto o = read_file(out, output_limit);
    auto e = read_file(err, output_limit);
    std::error_code ec;
    fs::remove(out, ec);
    fs::remove(err, ec);
    if (!o) {
        return std::unexpected(o.error());
    }
    if (!e) {
        return std::unexpected(e.error());
    }
    r.out = std::move(*o);
    r.err = std::move(*e);
    return r;
}

#ifdef _WIN32

std::wstring wide(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) {
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    }
    return w;
}

std::wstring lower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return c >= L'A' && c <= L'Z' ? c + 32 : c; });
    return s;
}

// The environment the child gets: this process's, with spec's variables set
// over it, sorted as Windows asks, in one block.
std::wstring environment_block(const std::vector<std::pair<std::string, std::string>>& set) {
    std::vector<std::wstring> entries;
    if (LPWCH block = GetEnvironmentStringsW(); block != nullptr) {
        for (const wchar_t* p = block; *p != L'\0'; p += wcslen(p) + 1) {
            entries.emplace_back(p);
        }
        FreeEnvironmentStringsW(block);
    }
    for (const auto& [k, v] : set) {
        const std::wstring key = lower(wide(k)) + L"=";
        std::erase_if(entries, [&](const std::wstring& e) {
            // Entries like "=C:=C:\dir" keep the drive's directory: never a match.
            return e.size() > key.size() && e[0] != L'=' && lower(e.substr(0, key.size())) == key;
        });
        entries.push_back(wide(k) + L"=" + wide(v));
    }
    std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) {
        return lower(a.substr(0, a.find(L'=', 1))) < lower(b.substr(0, b.find(L'=', 1)));
    });
    std::wstring out;
    for (const std::wstring& e : entries) {
        out += e;
        out += L'\0';
    }
    out += L'\0';
    return out;
}

struct Handle {
    HANDLE h = nullptr;
    Handle() = default;
    explicit Handle(HANDLE x) : h(x == INVALID_HANDLE_VALUE ? nullptr : x) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() {
        if (h != nullptr) {
            CloseHandle(h);
        }
    }
};

HANDLE inheritable(const fs::path& p, DWORD access, DWORD disposition) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    return CreateFileW(p.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa, disposition,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

#endif

}  // namespace

std::string windows_command_line(const std::vector<std::string>& argv) {
    std::string line;
    for (std::size_t i = 0; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        if (i > 0) {
            line += ' ';
        }
        if (!a.empty() && a.find_first_of(" \t\n\v\"") == std::string::npos) {
            line += a;
            continue;
        }
        line += '"';
        std::size_t slashes = 0;
        for (const char c : a) {
            if (c == '\\') {
                ++slashes;
                continue;
            }
            if (c == '"') {
                line.append(slashes * 2 + 1, '\\');
            } else {
                line.append(slashes, '\\');
            }
            slashes = 0;
            line += c;
        }
        line.append(slashes * 2, '\\');
        line += '"';
    }
    return line;
}

std::expected<ProcessResult, Error> run_process(const ProcessSpec& spec) {
    if (spec.argv.empty()) {
        return std::unexpected(io_error("no program to run"));
    }
    const auto [out_path, err_path] = output_files(spec.scratch);
    ProcessResult r;
#ifdef _WIN32
    {
        Handle out(inheritable(out_path, GENERIC_WRITE, CREATE_ALWAYS));
        Handle err(inheritable(err_path, GENERIC_WRITE, CREATE_ALWAYS));
        Handle in(inheritable(L"NUL", GENERIC_READ, OPEN_EXISTING));
        if (out.h == nullptr || err.h == nullptr || in.h == nullptr) {
            std::error_code ec;
            fs::remove(out_path, ec);
            fs::remove(err_path, ec);
            return std::unexpected(io_error("cannot make the output files for " + spec.argv[0]));
        }
        // Only these three handles are inherited: programs started at the
        // same time from other threads must not hold each other's files.
        HANDLE list[3] = {in.h, out.h, err.h};
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        std::vector<unsigned char> attr_mem(size);
        auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_mem.data());
        if (!InitializeProcThreadAttributeList(attrs, 1, 0, &size) ||
            !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, sizeof(list), nullptr,
                                       nullptr)) {
            return std::unexpected(io_error("cannot set up the handles for " + spec.argv[0]));
        }
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = in.h;
        si.StartupInfo.hStdOutput = out.h;
        si.StartupInfo.hStdError = err.h;
        si.lpAttributeList = attrs;
        std::wstring cmd = wide(windows_command_line(spec.argv));
        std::wstring env = environment_block(spec.env);
        const std::wstring cwd = spec.cwd.empty() ? std::wstring() : spec.cwd.wstring();
        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                       CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | CREATE_NO_WINDOW |
                                           EXTENDED_STARTUPINFO_PRESENT,
                                       env.data(), cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi);
        DeleteProcThreadAttributeList(attrs);
        if (!ok) {
            const DWORD e = GetLastError();
            std::error_code ec;
            fs::remove(out_path, ec);
            fs::remove(err_path, ec);
            return std::unexpected(io_error("cannot run " + spec.argv[0] + ": " +
                                            std::system_category().message(static_cast<int>(e))));
        }
        Handle process(pi.hProcess);
        Handle thread(pi.hThread);
        // In a job that ends with its last handle: when time runs out, the
        // program and whatever it started (cc1plus under the driver) end too.
        Handle job(CreateJobObjectW(nullptr, nullptr));
        if (job.h != nullptr) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
            li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &li, sizeof(li));
            AssignProcessToJobObject(job.h, process.h);
        }
        ResumeThread(thread.h);
        const auto ms = spec.timeout.count();
        const DWORD wait = WaitForSingleObject(process.h, ms > 0xFFFFFFF0LL ? INFINITE : static_cast<DWORD>(ms));
        if (wait != WAIT_OBJECT_0) {
            r.timed_out = true;
            if (job.h != nullptr) {
                TerminateJobObject(job.h, 1);
            } else {
                TerminateProcess(process.h, 1);
            }
            WaitForSingleObject(process.h, INFINITE);
        }
        DWORD code = 1;
        GetExitCodeProcess(process.h, &code);
        r.exit_code = static_cast<int>(code);
    }
#else
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_addopen(&fa, 2, err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (!spec.cwd.empty()) {
        posix_spawn_file_actions_addchdir_np(&fa, spec.cwd.c_str());
    }
    std::vector<std::string> env_strings;
    for (char** e = environ; *e != nullptr; ++e) {
        const std::string_view entry(*e);
        bool replaced = false;
        for (const auto& [k, v] : spec.env) {
            replaced = replaced || (entry.starts_with(k) && entry.size() > k.size() && entry[k.size()] == '=');
        }
        if (!replaced) {
            env_strings.emplace_back(entry);
        }
    }
    for (const auto& [k, v] : spec.env) {
        env_strings.push_back(k + "=" + v);
    }
    std::vector<char*> envp;
    for (std::string& s : env_strings) {
        envp.push_back(s.data());
    }
    envp.push_back(nullptr);
    std::vector<std::string> args = spec.argv;
    std::vector<char*> argvp;
    for (std::string& s : args) {
        argvp.push_back(s.data());
    }
    argvp.push_back(nullptr);
    pid_t pid = 0;
    // In a process group of its own: when time runs out, the program and
    // whatever it started (cc1plus under the driver) end too.
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);
    const int rc = posix_spawnp(&pid, argvp[0], &fa, &attr, argvp.data(), envp.data());
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) {
        std::error_code ec;
        fs::remove(out_path, ec);
        fs::remove(err_path, ec);
        return std::unexpected(io_error("cannot run " + spec.argv[0] + ": " + std::generic_category().message(rc)));
    }
    const auto deadline = std::chrono::steady_clock::now() + spec.timeout;
    int status = 0;
    for (;;) {
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            r.timed_out = true;
            kill(-pid, SIGKILL);
            waitpid(pid, &status, 0);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    r.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
#endif
    return collect(std::move(r), out_path, err_path);
}

}  // namespace hydrogen
