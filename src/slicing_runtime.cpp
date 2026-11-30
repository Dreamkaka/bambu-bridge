#include "slicing_runtime.hpp"

#include <algorithm>
#include <array>
#include <iterator>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <memory>
#else
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <Availability.h>
#include <sys/acl.h>
#endif
#if defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 34)
#define BAMBU_SPAWN_CLOSEFROM 1
#endif
#endif
#if defined(__APPLE__) && defined(POSIX_SPAWN_CLOEXEC_DEFAULT) && \
    defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 101500
#define BAMBU_SPAWN_CLOEXEC_DEFAULT 1
#endif
#endif

namespace bambu {
namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
constexpr auto poll_interval = std::chrono::milliseconds(10);

constexpr const char* allowed_env[] = {
    "PATH", "HOME", "USER", "LOGNAME", "TMPDIR", "TMP", "TEMP",
    "DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "XDG_RUNTIME_DIR",
    "LANG", "LANGUAGE", "LC_ALL", "LC_CTYPE", "LC_NUMERIC", "LC_TIME", "LC_COLLATE",
    "LC_MONETARY", "LC_MESSAGES", "LC_PAPER", "LC_NAME", "LC_ADDRESS", "LC_TELEPHONE",
    "LC_MEASUREMENT", "LC_IDENTIFICATION",
#ifdef _WIN32
    "SYSTEMROOT", "WINDIR", "USERPROFILE", "USERNAME", "HOMEDRIVE", "HOMEPATH",
    "APPDATA", "LOCALAPPDATA", "PROGRAMDATA",
#endif
};

SlicerExit stopped(Clock::time_point deadline, const std::atomic<bool>& cancelled) {
    if (cancelled.load(std::memory_order_relaxed)) return SlicerExit::cancelled;
    return Clock::now() >= deadline ? SlicerExit::timeout : SlicerExit::ok;
}

bool absolute_native_path(const fs::path& path) {
    return path.is_absolute() && path.native().find(fs::path::value_type{}) == fs::path::string_type::npos;
}

fs::path directory_name(fs::path path) {
    if (!absolute_native_path(path)) return {};
    // Ignore a trailing separator, but do not let '/link/.' bypass the
    // no-symlink/reparse check on the directory itself.
    while (!path.has_filename() && path != path.root_path()) {
        auto parent = path.parent_path();
        if (parent == path) break;
        path = std::move(parent);
    }
    const auto name = path.filename();
    return name == "." || name == ".." ? fs::path{} : path;
}

#ifdef _WIN32
class Handle {
public:
    explicit Handle(HANDLE value = nullptr) : value_(value) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { reset(); }
    explicit operator bool() const { return value_ && value_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const { return value_; }
    void reset(HANDLE value = nullptr) {
        if (*this) CloseHandle(value_);
        value_ = value;
    }
private:
    HANDLE value_;
};

struct LocalFreeDeleter {
    void operator()(void* value) const { LocalFree(value); }
};

class TokenUserSid {
public:
    TokenUserSid() {
        HANDLE raw_token;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) return;
        Handle token(raw_token);
        DWORD bytes = 0;
        GetTokenInformation(token.get(), TokenUser, nullptr, 0, &bytes);
        if (!bytes) return;
        data_.resize(bytes);
        if (GetTokenInformation(token.get(), TokenUser, data_.data(), bytes, &bytes))
            sid_ = reinterpret_cast<const TOKEN_USER*>(data_.data())->User.Sid;
    }
    PSID get() const { return sid_; }
private:
    std::vector<unsigned char> data_;
    PSID sid_ = nullptr;
};

HANDLE open_directory(const fs::path& path) {
    return CreateFileW(path.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
}

bool trusted_root_sid(PSID sid, PSID user, bool system_temp) {
    if (!IsValidSid(sid)) return false;
    if (EqualSid(sid, user) || IsWellKnownSid(sid, WinLocalSystemSid) ||
        IsWellKnownSid(sid, WinBuiltinAdministratorsSid)) return true;
    if (!system_temp) return false;
    // Only the normal inherited system temp root may also grant service control.
    // Recognize LocalService, NetworkService, and per-service S-1-5-80-* SIDs
    // (not the broad All Services group S-1-5-80-0).
    if (IsWellKnownSid(sid, WinLocalServiceSid) || IsWellKnownSid(sid, WinNetworkServiceSid))
        return true;
    constexpr SID_IDENTIFIER_AUTHORITY nt_authority = SECURITY_NT_AUTHORITY;
    const auto* authority = GetSidIdentifierAuthority(sid);
    return std::equal(std::begin(authority->Value), std::end(authority->Value),
                      std::begin(nt_authority.Value)) &&
           *GetSidSubAuthorityCount(sid) == 6 && *GetSidSubAuthority(sid, 0) == 80;
}

bool private_root(HANDLE directory, PSID user, bool system_temp) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(directory, &info) ||
        !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    DWORD volume_flags = 0;
    if (!GetVolumeInformationByHandleW(directory, nullptr, 0, nullptr, nullptr,
                                       &volume_flags, nullptr, 0) ||
        !(volume_flags & FILE_PERSISTENT_ACLS)) return false;

    PSID owner = nullptr;
    PACL acl = nullptr;
    PSECURITY_DESCRIPTOR raw_descriptor = nullptr;
    const DWORD error = GetSecurityInfo(directory, SE_FILE_OBJECT,
                                        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                        &owner, nullptr, &acl, nullptr, &raw_descriptor);
    std::unique_ptr<void, LocalFreeDeleter> descriptor(raw_descriptor);
    if (error != ERROR_SUCCESS || !owner || !EqualSid(owner, user) || !acl || !IsValidAcl(acl))
        return false;
    for (DWORD i = 0; i < acl->AceCount; ++i) {
        void* raw_ace = nullptr;
        if (!GetAce(acl, i, &raw_ace)) return false;
        const auto* header = static_cast<const ACE_HEADER*>(raw_ace);
        // Inherit-only entries do not apply to the root, and the children we
        // create have a protected DACL so they cannot inherit these entries.
        if ((header->AceFlags & INHERIT_ONLY_ACE) || header->AceType == ACCESS_DENIED_ACE_TYPE)
            continue;
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) return false;
        auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(raw_ace);
        if (trusted_root_sid(&ace->SidStart, user, system_temp)) continue;
        // A default backing directory may allow read/traverse access. No
        // other principal may modify it or delete/replace any child, and the
        // workspace never inherits these permissions.
        constexpr DWORD readonly = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
        if (!system_temp || (ace->Mask & ~readonly)) return false;
    }
    return true;
}

fs::path local_app_data() {
    const DWORD needed = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (!needed) return {};
    std::wstring value(needed, L'\0');
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), needed);
    if (!length || length >= needed) return {};
    value.resize(length);
    return directory_name(fs::path(std::move(value)));
}

bool random_bytes(std::array<unsigned char, 16>& bytes) {
    return BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

wchar_t upper_ascii(wchar_t c) { return c >= L'a' && c <= L'z' ? c - L'a' + L'A' : c; }

bool same_env_key(std::wstring_view wide, std::string_view ascii) {
    return wide.size() == ascii.size() &&
           std::equal(wide.begin(), wide.end(), ascii.begin(), [](wchar_t a, char b) {
               return upper_ascii(a) == upper_ascii(static_cast<unsigned char>(b));
           });
}

bool build_environment(const std::set<std::string>& excluded, std::vector<wchar_t>& block) {
    struct FreeEnvironment {
        void operator()(wchar_t* p) const { FreeEnvironmentStringsW(p); }
    };
    const std::unique_ptr<wchar_t, FreeEnvironment> env(GetEnvironmentStringsW());
    if (!env) return false;
    std::vector<std::wstring_view> keep;
    for (const wchar_t* entry = env.get(); *entry;) {
        const std::wstring_view pair(entry);
        entry += pair.size() + 1;
        const auto eq = pair.find(L'=');
        if (eq == 0 || eq == std::wstring_view::npos) continue;
        const auto name = pair.substr(0, eq);
        const auto matches = [name](std::string_view key) { return same_env_key(name, key); };
        if (std::any_of(std::begin(allowed_env), std::end(allowed_env), matches) &&
            std::none_of(excluded.begin(), excluded.end(), matches)) keep.push_back(pair);
    }
    std::sort(keep.begin(), keep.end(), [](auto a, auto b) {
        a = a.substr(0, a.find(L'='));
        b = b.substr(0, b.find(L'='));
        return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
            [](wchar_t x, wchar_t y) { return upper_ascii(x) < upper_ascii(y); });
    });
    for (const auto entry : keep) {
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(L'\0');
    }
    if (block.empty()) block.push_back(L'\0');
    block.push_back(L'\0');
    return true;
}

// Quote for the Microsoft CRT, not for cmd.exe or PowerShell.
void append_argument(std::wstring& command, std::wstring_view value) {
    if (!command.empty()) command.push_back(L' ');
    command.push_back(L'"');
    size_t backslashes = 0;
    for (const auto c : value) {
        if (c == L'\\') { ++backslashes; continue; }
        command.append(c == L'"' ? 2 * backslashes + 1 : backslashes, L'\\');
        backslashes = 0;
        command.push_back(c);
    }
    command.append(2 * backslashes, L'\\');
    command.push_back(L'"');
}

class HandleList {
public:
    bool initialize(HANDLE handle) {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        if (!bytes) return false;
        data_.resize(bytes);
        auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(data_.data());
        if (!InitializeProcThreadAttributeList(list, 1, 0, &bytes)) return false;
        list_ = list;
        inherited_ = handle;
        return UpdateProcThreadAttribute(list_, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                         &inherited_, sizeof(inherited_), nullptr, nullptr) != FALSE;
    }
    ~HandleList() { if (list_) DeleteProcThreadAttributeList(list_); }
    LPPROC_THREAD_ATTRIBUTE_LIST get() const { return list_; }
private:
    std::vector<unsigned char> data_;
    LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
    HANDLE inherited_ = nullptr;
};

SlicerExit run_native(const fs::path& python, const fs::path& helper, const fs::path& cwd,
                      std::string_view mode, const std::set<std::string>& excluded,
                      Clock::time_point deadline, const std::atomic<bool>& cancelled) {
    std::wstring command;
    append_argument(command, python.native());
    append_argument(command, L"-I");
    append_argument(command, helper.native());
    append_argument(command, std::wstring(mode.begin(), mode.end()));
    append_argument(command, L"request.json");
    append_argument(command, L"response.json");
    std::vector<wchar_t> env;
    if (!build_environment(excluded, env)) return SlicerExit::failed;

    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    Handle null_file(CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    HandleList handle_list;
    if (!null_file || !handle_list.initialize(null_file.get())) return SlicerExit::failed;
    Handle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
                                         &limits, sizeof(limits))) return SlicerExit::failed;

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = startup.StartupInfo.hStdOutput =
        startup.StartupInfo.hStdError = null_file.get();
    startup.lpAttributeList = handle_list.get();
    PROCESS_INFORMATION child{};
    auto result = stopped(deadline, cancelled);
    if (result != SlicerExit::ok) return result;
    if (!CreateProcessW(python.c_str(), command.data(), nullptr, nullptr, TRUE,
                        CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT |
                            EXTENDED_STARTUPINFO_PRESENT,
                        env.data(), cwd.c_str(), &startup.StartupInfo, &child))
        return SlicerExit::failed;
    Handle process(child.hProcess), thread(child.hThread);
    null_file.reset();
    if (!AssignProcessToJobObject(job.get(), process.get())) {
        // The child has never run. Never continue without tree containment.
        TerminateProcess(process.get(), 1);
        WaitForSingleObject(process.get(), INFINITE);
        return SlicerExit::failed;
    }

    result = stopped(deadline, cancelled);
    if (result == SlicerExit::ok) {
        if (ResumeThread(thread.get()) == static_cast<DWORD>(-1)) result = SlicerExit::failed;
        else {
            for (;;) {
                result = stopped(deadline, cancelled);
                if (result != SlicerExit::ok) break;
                const auto remaining = deadline - Clock::now();
                const auto delay = std::chrono::ceil<std::chrono::milliseconds>(
                    (std::min)(Clock::duration(poll_interval), (std::max)(remaining, Clock::duration::zero())));
                const DWORD wait = WaitForSingleObject(process.get(), static_cast<DWORD>(delay.count()));
                if (wait == WAIT_TIMEOUT) continue;
                result = stopped(deadline, cancelled);
                if (result == SlicerExit::ok) {
                    DWORD code = 1;
                    if (wait != WAIT_OBJECT_0 || !GetExitCodeProcess(process.get(), &code) || code)
                        result = SlicerExit::failed;
                }
                break;
            }
        }
    }

    // Also terminate leftovers on normal exit. Wait until the job has no active
    // processes so descendants cannot keep writing while the workspace is used.
    if (TerminateJobObject(job.get(), 1)) {
        for (;;) {
            JOBOBJECT_BASIC_ACCOUNTING_INFORMATION counts{};
            if (!QueryInformationJobObject(job.get(), JobObjectBasicAccountingInformation,
                                           &counts, sizeof(counts), nullptr)) {
                if (result == SlicerExit::ok) result = SlicerExit::failed;
                break;
            }
            if (!counts.ActiveProcesses) break;
            std::this_thread::sleep_for(poll_interval);
        }
    } else if (result == SlicerExit::ok) {
        result = SlicerExit::failed;
    }
    job.reset(); // Kill-on-close covers any explicit termination failure.
    WaitForSingleObject(process.get(), INFINITE);
    return result;
}

#else
class Fd {
public:
    explicit Fd(int value) : value_(value) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { if (value_ >= 0) close(value_); }
    int get() const { return value_; }
private:
    int value_;
};

constexpr int directory_flags = O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC |
#if defined(O_PATH)
    O_PATH;
#elif defined(O_SEARCH)
    O_SEARCH;
#else
    O_RDONLY;
#endif

bool private_root(int fd, bool system_temp) {
    struct stat info{};
    if (fstat(fd, &info) != 0 || !S_ISDIR(info.st_mode)) return false;
    if (system_temp) {
        if (info.st_uid != geteuid() && info.st_uid != 0) return false;
        // /tmp is usually shared; a sticky directory prevents other users
        // from replacing the atomically created owner-only subdirectory.
        if ((info.st_mode & 0022) && !(info.st_mode & S_ISVTX)) return false;
    } else if (info.st_uid != geteuid() || (info.st_mode & 0077)) {
        return false;
    }
#ifdef __APPLE__
    // Darwin's extended ACL grants need not be reflected in the mode bits.
    acl_t acl = acl_get_fd_np(fd, ACL_TYPE_EXTENDED);
    if (!acl) return errno == ENOENT || errno == ENOTSUP;
    acl_entry_t entry;
    const int result = acl_get_entry(acl, ACL_FIRST_ENTRY, &entry);
    const int error = errno;
    acl_free(acl);
    return result < 0 && (error == EINVAL || error == ENOENT); // Empty extended ACL.
#else
    return true;
#endif
}

bool random_bytes(std::array<unsigned char, 16>& bytes) {
    const Fd rng(open("/dev/urandom", O_RDONLY | O_CLOEXEC));
    if (rng.get() < 0) return false;
    for (size_t offset = 0; offset < bytes.size();) {
        const auto count = read(rng.get(), bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        offset += static_cast<size_t>(count);
    }
    return true;
}

#if defined(BAMBU_SPAWN_CLOSEFROM) || defined(BAMBU_SPAWN_CLOEXEC_DEFAULT)
int spawn_isolated(pid_t& child, const char* python, const char* cwd,
                   char* const* args, char* const* env) {
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) return -1;
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        return -1;
    }
    short flags = POSIX_SPAWN_SETPGROUP;
#ifdef BAMBU_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    const bool configured = posix_spawnattr_setflags(&attr, flags) == 0 &&
        posix_spawnattr_setpgroup(&attr, 0) == 0 &&
        posix_spawn_file_actions_addchdir_np(&actions, cwd) == 0 &&
        posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDWR, 0) == 0 &&
        posix_spawn_file_actions_adddup2(&actions, STDIN_FILENO, STDOUT_FILENO) == 0 &&
        posix_spawn_file_actions_adddup2(&actions, STDIN_FILENO, STDERR_FILENO) == 0
#ifdef BAMBU_SPAWN_CLOSEFROM
        && posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1) == 0
#endif
        ;
    const int result = configured ? posix_spawn(&child, python, &actions, &attr, args, env) : -1;
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    return result;
}
#endif

#ifndef BAMBU_SPAWN_CLOSEFROM
int descriptor_limit() {
    struct rlimit limit{};
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0) return -1;
    int bound = limit.rlim_max >= INT_MAX ? INT_MAX : static_cast<int>(limit.rlim_max);
    // A lowered limit does not close already-open descriptors above that limit.
    // Where available, account for those descriptors before forking as well.
#ifdef __linux__
    DIR* entries = opendir("/proc/self/fd");
#else
    DIR* entries = opendir("/dev/fd");
#endif
    if (entries) {
        while (const auto* entry = readdir(entries)) {
            char* end = nullptr;
            const auto number = std::strtol(entry->d_name, &end, 10);
            if (!*end && number >= bound && number < INT_MAX) bound = static_cast<int>(number + 1);
        }
        closedir(entries);
    }
    return bound == INT_MAX ? -1 : bound;
}

int fork_isolated(pid_t& child, const char* python, const char* cwd,
                  char* const* args, char* const* env) {
    const Fd null_file(open("/dev/null", O_RDWR | O_CLOEXEC));
    if (null_file.get() < 0) return -1;
    const Fd moved(null_file.get() <= STDERR_FILENO
                       ? fcntl(null_file.get(), F_DUPFD_CLOEXEC, STDERR_FILENO + 1) : -1);
    const int null_fd = null_file.get() <= STDERR_FILENO ? moved.get() : null_file.get();
    const int bound = descriptor_limit();
    if (null_fd < 0 || bound < 0) return -1;

    child = fork();
    if (child < 0) return -1;
    if (child == 0) {
        // No library allocation, locks, environment lookup, or filesystem C++
        // operations in the post-fork child of the multithreaded bridge.
        if (setpgid(0, 0) != 0 || chdir(cwd) != 0 ||
            dup2(null_fd, STDIN_FILENO) < 0 || dup2(null_fd, STDOUT_FILENO) < 0 ||
            dup2(null_fd, STDERR_FILENO) < 0) _exit(127);
        for (int fd = STDERR_FILENO + 1; fd < bound; ++fd) close(fd);
        execve(python, args, env);
        _exit(127);
    }
    // Establish the group from either side so an immediate cancellation cannot
    // kill before the group exists. EACCES after the child execs is harmless.
    while (setpgid(child, child) != 0 && errno == EINTR) {}
    return 0;
}
#endif

int launch(pid_t& child, const char* python, const char* cwd, char* const* args, char* const* env) {
#ifdef BAMBU_SPAWN_CLOSEFROM
    return spawn_isolated(child, python, cwd, args, env);
#else
#ifdef BAMBU_SPAWN_CLOEXEC_DEFAULT
    if (__builtin_available(macOS 10.15, *)) return spawn_isolated(child, python, cwd, args, env);
#endif
    return fork_isolated(child, python, cwd, args, env);
#endif
}

SlicerExit run_native(const fs::path& python, const fs::path& helper, const fs::path& cwd,
                      std::string_view mode, const std::set<std::string>& excluded,
                      Clock::time_point deadline, const std::atomic<bool>& cancelled) {
    std::array<std::string, 6> argv{python.native(), "-I", helper.native(), std::string(mode),
                                    "request.json", "response.json"};
    std::array<char*, 7> args{};
    for (size_t i = 0; i < argv.size(); ++i) args[i] = argv[i].data();
    std::vector<std::string> variables;
    for (const char* name : allowed_env) {
        if (excluded.count(name)) continue;
        if (const char* value = std::getenv(name))
            variables.emplace_back(std::string(name) + '=' + value);
    }
    std::vector<char*> env;
    env.reserve(variables.size() + 1);
    for (auto& variable : variables) env.push_back(variable.data());
    env.push_back(nullptr);

    auto result = stopped(deadline, cancelled);
    if (result != SlicerExit::ok) return result;
    pid_t child = -1;
    if (launch(child, python.c_str(), cwd.c_str(), args.data(), env.data()) != 0)
        return SlicerExit::failed;
    for (;;) {
        result = stopped(deadline, cancelled);
        if (result != SlicerExit::ok) break;
        siginfo_t info{};
        if (waitid(P_PID, child, &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
            if (errno == EINTR) continue;
            // A process-wide reaper would invalidate the PID; do not signal it.
            if (errno == ECHILD) return SlicerExit::failed;
            result = SlicerExit::failed;
            break;
        }
        if (info.si_pid == child) {
            result = stopped(deadline, cancelled);
            break;
        }
        std::this_thread::sleep_until((std::min)(deadline, Clock::now() + poll_interval));
    }

    // Keep the group leader unreaped during cleanup so its PID/PGID cannot
    // be recycled, even on normal exit with descendants still in the group.
    kill(-child, SIGKILL);
    kill(child, SIGKILL);
    int status = 0;
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    if (result == SlicerExit::ok && (waited != child || !WIFEXITED(status) || WEXITSTATUS(status)))
        return SlicerExit::failed;
    return result;
}
#endif
} // namespace

bool is_private_slicing_root(const fs::path& path) {
    const auto base = directory_name(path);
    if (base.empty()) return false;
#ifdef _WIN32
    const TokenUserSid user;
    const Handle root(open_directory(base));
    return user.get() && root && private_root(root.get(), user.get(), false);
#else
    const Fd root(open(base.c_str(), directory_flags));
    return root.get() >= 0 && private_root(root.get(), false);
#endif
}

std::string slicing_random_id() {
    std::array<unsigned char, 16> bytes{};
    if (!random_bytes(bytes)) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string id(2 * bytes.size(), '\0');
    for (size_t i = 0; i < bytes.size(); ++i) {
        id[2 * i] = hex[bytes[i] >> 4];
        id[2 * i + 1] = hex[bytes[i] & 15];
    }
    return id;
}

fs::path create_private_temp_dir(const fs::path& parent) {
    std::error_code error;
    const bool system_temp = parent.empty();
    auto base = directory_name(system_temp ? fs::temp_directory_path(error) : parent);
#ifdef _WIN32
    const TokenUserSid user;
    if (!user.get()) return {};
    Handle root(error || base.empty() ? INVALID_HANDLE_VALUE : open_directory(base));
    if (!root || !private_root(root.get(), user.get(), system_temp)) {
        if (!system_temp) return {};
        // TEMP can be redirected to a shared/mutable directory. Try the
        // profile's local data directory under the same ACL checks instead.
        base = local_app_data();
        if (base.empty()) return {};
        root.reset(open_directory(base));
        if (!root || !private_root(root.get(), user.get(), true)) return {};
    }
    // Explicit owner and protected user-only DACL at creation, including for
    // custom roots. Descendant files/directories inherit the user-only ACL.
    alignas(ACL) std::array<unsigned char, sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) +
                                           SECURITY_MAX_SID_SIZE> acl_bytes{};
    auto* acl = reinterpret_cast<PACL>(acl_bytes.data());
    SECURITY_DESCRIPTOR descriptor{};
    if (!InitializeAcl(acl, static_cast<DWORD>(acl_bytes.size()), ACL_REVISION) ||
        !AddAccessAllowedAceEx(acl, ACL_REVISION, CONTAINER_INHERIT_ACE | OBJECT_INHERIT_ACE,
                               FILE_ALL_ACCESS, user.get()) ||
        !InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorOwner(&descriptor, user.get(), FALSE) ||
        !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE) ||
        !SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED)) return {};
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), &descriptor, FALSE};
#else
    if (error || base.empty()) return {};
    const Fd root(open(base.c_str(), directory_flags));
    if (root.get() < 0 || !private_root(root.get(), system_temp)) return {};
#endif
    for (int attempt = 0; attempt < 8; ++attempt) {
        const auto id = slicing_random_id();
        if (id.empty()) return {};
        const auto name = "bambu-bridge-" + id;
        auto path = base / name;
#ifdef _WIN32
        if (CreateDirectoryW(path.c_str(), &attributes)) return path;
        if (GetLastError() != ERROR_ALREADY_EXISTS) return {};
#else
        if (mkdirat(root.get(), name.c_str(), 0700) == 0) {
            const Fd created(openat(root.get(), name.c_str(), directory_flags));
            if (created.get() >= 0 && private_root(created.get(), false)) return path;
            unlinkat(root.get(), name.c_str(), AT_REMOVEDIR);
            return {};
        }
        if (errno != EEXIST) return {};
#endif
    }
    return {};
}

SlicerExit run_slicer_helper(const fs::path& python, const fs::path& helper, const fs::path& cwd,
                            std::string_view mode, const std::set<std::string>& excluded_env,
                            Clock::time_point deadline, const std::atomic<bool>& cancelled) {
    const auto result = stopped(deadline, cancelled);
    if (result != SlicerExit::ok) return result;
    if (!absolute_native_path(python) || !absolute_native_path(helper) || !absolute_native_path(cwd) ||
        (mode != "catalog" && mode != "slice" && mode != "inspect")) return SlicerExit::failed;
    return run_native(python, helper, cwd, mode, excluded_env, deadline, cancelled);
}

} // namespace bambu
