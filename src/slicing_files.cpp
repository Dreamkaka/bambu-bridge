#include "slicing_files.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>
#include <vector>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace bambu {
namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
constexpr std::size_t max_model_path = 4096;
constexpr std::uint64_t max_model_size = 256 * 1024 * 1024;
constexpr std::string_view separators = "/\\";
constexpr const char* invalid_model = "invalid_model";
constexpr const char* workspace_error = "workspace_error";
constexpr const char* deadline_error = "deadline";

struct Budget {
    Clock::time_point deadline;
    const std::atomic<bool>& cancelled;

    bool stopped() const {
        return cancelled.load(std::memory_order_relaxed) || Clock::now() >= deadline;
    }
};

char ascii_lower(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

bool ends_in(std::string_view name, std::string_view suffix) {
    return name.size() >= suffix.size() &&
           std::equal(suffix.rbegin(), suffix.rend(), name.rbegin(),
                      [](char want, char got) { return want == ascii_lower(got); });
}

bool clean_utf8(std::string_view text) {
    for (std::size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i++]);
        unsigned cp = first;
        if (first >= 0x80) {
            unsigned count, min;
            if (first >= 0xc2 && first <= 0xdf) { count = 1; min = 0x80; cp &= 0x1f; }
            else if (first >= 0xe0 && first <= 0xef) { count = 2; min = 0x800; cp &= 0x0f; }
            else if (first >= 0xf0 && first <= 0xf4) { count = 3; min = 0x10000; cp &= 0x07; }
            else return false;
            if (text.size() - i < count) return false;
            while (count--) {
                const auto next = static_cast<unsigned char>(text[i++]);
                if ((next & 0xc0) != 0x80) return false;
                cp = (cp << 6) | (next & 0x3f);
            }
            if (cp < min || (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) return false;
        }
        if (cp < 32 || (cp >= 0x7f && cp <= 0x9f)) return false;
    }
    return true;
}

bool valid_size(std::uint64_t size) {
    return size > 0 && size <= max_model_size;
}

#ifdef _WIN32
using NativeFile = HANDLE;
const NativeFile no_file = INVALID_HANDLE_VALUE;

std::ptrdiff_t read_bytes(NativeFile file, char* buffer, std::size_t size) {
    DWORD count = 0;
    if (!ReadFile(file, buffer, static_cast<DWORD>(size), &count, nullptr))
        return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
    return count;
}

std::ptrdiff_t write_bytes(NativeFile file, const char* buffer, std::size_t size) {
    DWORD count = 0;
    if (!WriteFile(file, buffer, static_cast<DWORD>(size), &count, nullptr)) return -1;
    return count;
}

bool close_file(NativeFile file) { return CloseHandle(file) != FALSE; }
#else
using NativeFile = int;
constexpr NativeFile no_file = -1;

std::ptrdiff_t read_bytes(NativeFile file, char* buffer, std::size_t size) {
    return read(file, buffer, size);
}

std::ptrdiff_t write_bytes(NativeFile file, const char* buffer, std::size_t size) {
    return write(file, buffer, size);
}

bool close_file(NativeFile file) { return close(file) == 0; }
#endif

class File {
public:
    explicit File(NativeFile value = no_file) : value_(value) {}
    File(File&& other) noexcept : value_(std::exchange(other.value_, no_file)) {}
    File& operator=(File&& other) noexcept {
        close();
        value_ = std::exchange(other.value_, no_file);
        return *this;
    }
    ~File() { close(); }
    explicit operator bool() const { return value_ != no_file; }
    NativeFile get() const { return value_; }
    bool close() { return !*this || close_file(std::exchange(value_, no_file)); }
private:
    NativeFile value_;
};

const char* copy_model(NativeFile in, NativeFile out, std::uint64_t expected, const Budget& budget) {
    std::array<char, 64 * 1024> buffer;
    auto remaining = expected;
    for (;;) {
        if (budget.stopped()) return deadline_error;
        // Read through EOF, including one byte beyond the expected size, to
        // catch growth without writing excess bytes into the workspace.
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), remaining + 1));
        const auto count = read_bytes(in, buffer.data(), want);
        if (count < 0) {
#ifndef _WIN32
            if (errno == EINTR) continue;
#endif
            return workspace_error;
        }
        if (!count) return remaining ? invalid_model : nullptr;
        if (static_cast<std::uint64_t>(count) > remaining) return invalid_model;
        for (std::ptrdiff_t offset = 0; offset < count;) {
            if (budget.stopped()) return deadline_error;
            const auto written = write_bytes(out, buffer.data() + offset, static_cast<std::size_t>(count - offset));
#ifndef _WIN32
            if (written < 0 && errno == EINTR) continue;
#endif
            if (written <= 0) return workspace_error;
            offset += written;
        }
        remaining -= static_cast<std::uint64_t>(count);
    }
}

#ifdef _WIN32
constexpr std::size_t max_native_path = 32766; // Leave room for a terminating NUL.
constexpr std::wstring_view win_separators = L"/\\";
constexpr DWORD directory_access = FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
constexpr DWORD directory_share = FILE_SHARE_READ | FILE_SHARE_WRITE; // Deliberately no FILE_SHARE_DELETE.

bool win_component(std::wstring_view name) {
    return !name.empty() && name.back() != L'.' && name.back() != L' ' &&
           name.find_first_of(L"/\\:*?\"<>|") == std::wstring_view::npos &&
           std::none_of(name.begin(), name.end(), [](wchar_t c) { return c < 32 || (c >= 0x7f && c <= 0x9f); });
}

// Split a canonical DOS drive or UNC share root from the components that must
// be opened individually. Do not accept the Win32 device namespace.
bool win_root(std::wstring_view& path, std::wstring& root, bool& drive) {
    if (path.size() > max_native_path || path.empty()) return false;
    const bool extended = path.substr(0, 4) == L"\\\\?\\";
    if (extended) path.remove_prefix(4);
    drive = path.size() >= 3 && ((path[0] >= L'A' && path[0] <= L'Z') ||
                                (path[0] >= L'a' && path[0] <= L'z')) &&
            path[1] == L':' && win_separators.find(path[2]) != std::wstring_view::npos;
    if (drive) {
        root = L"\\\\?\\";
        root.append(path.substr(0, 2));
        root += L'\\';
        path.remove_prefix(3);
        return true;
    }
    if (extended) {
        if (path.substr(0, 4) != L"UNC\\") return false;
        path.remove_prefix(4);
    } else {
        if (path.size() < 2 || path.substr(0, 2).find_first_not_of(win_separators) != std::wstring_view::npos)
            return false;
        path.remove_prefix(2);
    }
    const auto server_end = path.find_first_of(win_separators);
    if (server_end == std::wstring_view::npos) return false;
    const auto server = path.substr(0, server_end);
    path.remove_prefix(server_end + 1);
    const auto share_end = path.find_first_of(win_separators);
    const auto share = path.substr(0, share_end);
    if (!win_component(server) || !win_component(share)) return false;
    root = L"\\\\?\\UNC\\";
    root.append(server);
    root += L'\\';
    root.append(share);
    root += L'\\';
    path.remove_prefix(share_end == std::wstring_view::npos ? path.size() : share_end + 1);
    return true;
}

std::wstring_view next_win_component(std::wstring_view& path) {
    const auto start = path.find_first_not_of(win_separators);
    path.remove_prefix(start == std::wstring_view::npos ? path.size() : start);
    const auto end = path.find_first_of(win_separators);
    const auto name = path.substr(0, end);
    path.remove_prefix(end == std::wstring_view::npos ? path.size() : end + 1);
    return name;
}

bool ordinary_directory(HANDLE file) {
    BY_HANDLE_FILE_INFORMATION info{};
    return GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) &&
           !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) &&
           (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
}

File open_win_directory(const std::wstring& path) {
    File file(CreateFileW(path.c_str(), directory_access, directory_share, nullptr, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (file && ordinary_directory(file.get())) return file;
    return File();
}

// CreateFileW establishes the trusted root. After that use a single-component
// open relative to a held directory HANDLE. Win32 has no openat equivalent:
// CreateFileW on successively longer paths would re-resolve ancestors and can
// race with a junction set in place even when directory renames are blocked.
// These are the NtCreateFile dispositions/options from the Windows DDK.
constexpr ULONG nt_open = 1, nt_create = 2;
constexpr ULONG nt_directory = 0x1, nt_non_directory = 0x40;
constexpr ULONG nt_sync = 0x20, nt_no_follow = 0x00200000;
constexpr ULONG nt_case_insensitive = 0x40, nt_dont_reparse = 0x1000;

File open_relative(HANDLE directory, std::wstring_view name, ACCESS_MASK access,
                   ULONG share, ULONG disposition, ULONG type) {
    using NtCreateFileFn = NTSTATUS (NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
                                           PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
    static const auto create = reinterpret_cast<NtCreateFileFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile"));
    if (!create || !win_component(name) || name.size() > max_native_path) return File();
    const auto bytes = static_cast<USHORT>(name.size() * sizeof(wchar_t));
    UNICODE_STRING object_name{bytes, bytes, const_cast<wchar_t*>(name.data())};
    OBJECT_ATTRIBUTES attrs{};
    attrs.Length = sizeof(attrs);
    attrs.RootDirectory = directory;
    attrs.ObjectName = &object_name;
    attrs.Attributes = nt_case_insensitive | nt_dont_reparse; // No OBJ_INHERIT.
    IO_STATUS_BLOCK result{};
    HANDLE file = no_file;
    if (create(&file, access | SYNCHRONIZE, &attrs, &result, nullptr, FILE_ATTRIBUTE_NORMAL,
               share, disposition, type | nt_sync | nt_no_follow, nullptr, 0) < 0) return File();
    return File(file);
}

bool walk_win_inbox(const fs::path& inbox, std::vector<File>& dirs, const Budget& budget) {
    if (budget.stopped()) return false;
    std::wstring_view path(inbox.native());
    std::wstring root;
    bool drive = false;
    if (!win_root(path, root, drive)) return false;
    auto base = open_win_directory(root);
    if (!base) return false;
    if (drive) {
        // A SUBST drive can name an arbitrary directory (with unchecked
        // ancestors); require a real volume root for the drive spelling.
        wchar_t volume_path[2]{};
        if (GetFinalPathNameByHandleW(base.get(), volume_path, 2, VOLUME_NAME_NONE) != 1 ||
            volume_path[0] != L'\\') return false;
    }
    dirs.push_back(std::move(base));
    for (auto name = next_win_component(path); !name.empty(); name = next_win_component(path)) {
        if (budget.stopped()) return false;
        if (name == L".") continue;
        auto dir = open_relative(dirs.back().get(), name, directory_access, directory_share, nt_open, nt_directory);
        if (!dir || !ordinary_directory(dir.get())) return false;
        dirs.push_back(std::move(dir));
    }
    return true;
}

File open_win_workspace(const fs::path& workspace) {
    // The caller just created this private directory under its trusted work
    // root. Use extended Win32 syntax and require a non-reparse leaf.
    std::wstring_view path(workspace.native());
    std::wstring full;
    bool drive = false;
    if (!win_root(path, full, drive)) return File();
    for (auto part = next_win_component(path); !part.empty(); part = next_win_component(path)) {
        if (part == L".") continue;
        if (!win_component(part)) return File();
        if (full.back() != L'\\') full += L'\\';
        full.append(part);
    }
    if (full.size() > max_native_path) return File();
    return open_win_directory(full);
}

struct SourceInfo {
    FILE_BASIC_INFO basic{};
    FILE_STANDARD_INFO standard{};

    bool read(HANDLE file) {
        return GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic)) &&
               GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard));
    }

    bool ordinary() const {
        return !(basic.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) &&
               !standard.Directory && !standard.DeletePending && valid_size(size());
    }

    std::uint64_t size() const { return static_cast<std::uint64_t>(standard.EndOfFile.QuadPart); }
    bool unchanged(const SourceInfo& other) const {
        return size() == other.size() && basic.LastWriteTime.QuadPart == other.basic.LastWriteTime.QuadPart &&
               basic.ChangeTime.QuadPart == other.basic.ChangeTime.QuadPart;
    }
};

const char* snapshot(const fs::path& inbox, std::string_view model, const fs::path& workspace,
                     SliceModelKind kind, const Budget& budget) {
    std::array<wchar_t, max_model_path> wide;
    const auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, model.data(),
                                           static_cast<int>(model.size()), wide.data(), static_cast<int>(wide.size()));
    if (!length) return invalid_model;
    std::wstring_view path(wide.data(), static_cast<std::size_t>(length));
    std::vector<File> dirs;
    if (!walk_win_inbox(inbox, dirs, budget)) return invalid_model;
    auto name = next_win_component(path);
    for (; !path.empty(); name = next_win_component(path)) {
        if (budget.stopped()) return deadline_error;
        auto dir = open_relative(dirs.back().get(), name, directory_access, directory_share, nt_open, nt_directory);
        if (!dir || !ordinary_directory(dir.get())) return invalid_model;
        dirs.push_back(std::move(dir));
    }
    if (budget.stopped()) return deadline_error;
    auto input = open_relative(dirs.back().get(), name, FILE_READ_DATA | FILE_READ_ATTRIBUTES,
                               FILE_SHARE_READ, nt_open, nt_non_directory);
    SourceInfo before;
    if (!input || GetFileType(input.get()) != FILE_TYPE_DISK || !before.read(input.get()) || !before.ordinary())
        return invalid_model;
    if (budget.stopped()) return deadline_error;
    const auto target = open_win_workspace(workspace);
    if (!target) return workspace_error;
    if (budget.stopped()) return deadline_error;
    auto output = open_relative(target.get(), kind == SliceModelKind::stl ? L"model.stl" : L"model.3mf",
                                FILE_WRITE_DATA | DELETE, 0, nt_create, nt_non_directory);
    if (!output) return workspace_error;
    const auto* error = copy_model(input.get(), output.get(), before.size(), budget);
    SourceInfo after;
    if (!error) {
        if (!after.read(input.get())) error = workspace_error;
        else if (!after.ordinary() || !before.unchanged(after)) error = invalid_model;
    }
    if (budget.stopped()) error = deadline_error;
    if (error) {
        // Delete only the newly created file, via its handle, not by resolving
        // a user-supplied name or touching an existing destination.
        FILE_DISPOSITION_INFO disposition{TRUE};
        SetFileInformationByHandle(output.get(), FileDispositionInfo, &disposition, sizeof(disposition));
    }
    if (!output.close() && !error) return workspace_error;
    return error;
}

#else

constexpr int directory_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

bool absolute_path(const fs::path& path) {
    return path.is_absolute() && path.native().size() <= max_model_path &&
           path.native().find('\0') == std::string::npos;
}

File open_inbox(const fs::path& inbox, const Budget& budget) {
    if (!absolute_path(inbox) || budget.stopped()) return File();
    File dir(open("/", directory_flags));
    // The first iterator element is the POSIX root directory.
    for (auto part = std::next(inbox.begin()); part != inbox.end(); ++part) {
        if (!dir || budget.stopped() || *part == "..") return File();
        if (part->empty() || *part == ".") continue;
        // Walk the provided spelling, not canonical()/lexically_normal(),
        // which could erase an unchecked component before we open it.
        dir = File(openat(dir.get(), part->c_str(), directory_flags));
    }
    return dir;
}

File open_posix_workspace(const fs::path& workspace) {
    if (!absolute_path(workspace)) return File();
    // A trailing slash can force symlink traversal despite O_NOFOLLOW.
    const auto stripped = workspace.has_filename() ? fs::path{} : workspace.parent_path();
    const auto& name = workspace.has_filename() ? workspace : stripped;
    if (!name.has_filename() || name.filename() == "." || name.filename() == "..") return File();
    return File(open(name.c_str(), directory_flags));
}

bool ordinary(const struct stat& info) {
    return S_ISREG(info.st_mode) && info.st_size > 0 && valid_size(static_cast<std::uint64_t>(info.st_size));
}

bool same_inode(const struct stat& a, const struct stat& b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool unchanged(const struct stat& a, const struct stat& b) {
#ifdef __APPLE__
    const auto am = a.st_mtimespec, bm = b.st_mtimespec, ac = a.st_ctimespec, bc = b.st_ctimespec;
#else
    const auto am = a.st_mtim, bm = b.st_mtim, ac = a.st_ctim, bc = b.st_ctim;
#endif
    return a.st_size == b.st_size && am.tv_sec == bm.tv_sec && am.tv_nsec == bm.tv_nsec &&
           ac.tv_sec == bc.tv_sec && ac.tv_nsec == bc.tv_nsec;
}

const char* snapshot(const fs::path& inbox, std::string_view model, const fs::path& workspace,
                     SliceModelKind kind, const Budget& budget) {
    auto dir = open_inbox(inbox, budget);
    if (!dir) return invalid_model;
    std::array<char, max_model_path + 1> name;
    for (;;) {
        if (budget.stopped()) return deadline_error;
        const auto end = model.find_first_of(separators);
        const auto part = model.substr(0, end);
        std::copy(part.begin(), part.end(), name.begin());
        name[part.size()] = '\0';
        if (end == std::string_view::npos) break;
        dir = File(openat(dir.get(), name.data(), directory_flags));
        if (!dir) return invalid_model;
        model.remove_prefix(end + 1);
    }
    struct stat entry{}, before{};
    if (fstatat(dir.get(), name.data(), &entry, AT_SYMLINK_NOFOLLOW) != 0 || !ordinary(entry)) return invalid_model;
    if (budget.stopped()) return deadline_error;
    // Reject raced symlinks at open; don't hang on a FIFO substituted after
    // the precheck. Check the actual opened inode before reading any bytes.
    File input(openat(dir.get(), name.data(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY));
    if (!input || fstat(input.get(), &before) != 0 || !ordinary(before) || !same_inode(entry, before))
        return invalid_model;
    if (budget.stopped()) return deadline_error;
    const auto target = open_posix_workspace(workspace);
    if (!target) return workspace_error;
    if (budget.stopped()) return deadline_error;
    const auto* dest = kind == SliceModelKind::stl ? "model.stl" : "model.3mf";
    File output(openat(target.get(), dest, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!output) return workspace_error;
    const auto* error = copy_model(input.get(), output.get(), static_cast<std::uint64_t>(before.st_size), budget);
    struct stat after{};
    if (!error) {
        if (fstat(input.get(), &after) != 0) error = workspace_error;
        else if (!ordinary(after) || !unchanged(before, after)) error = invalid_model;
    }
    if (!output.close() && !error) error = workspace_error;
    if (budget.stopped()) error = deadline_error;
    if (error) unlinkat(target.get(), dest, 0);
    return error;
}

#endif
} // namespace

SliceModelKind slice_model_kind(std::string_view model) {
    if (model.empty() || model.size() > max_model_path || model.find(':') != std::string_view::npos || !clean_utf8(model))
        return SliceModelKind::invalid;
    for (;;) {
        const auto end = model.find_first_of(separators);
        const auto part = model.substr(0, end);
        if (part.empty() || part == "." || part == "..") return SliceModelKind::invalid;
#ifdef _WIN32
        if (part.back() == '.' || part.back() == ' ' || part.find_first_of("*?\"<>|") != std::string_view::npos)
            return SliceModelKind::invalid;
#endif
        if (end == std::string_view::npos) {
            if (part.size() <= 4) return SliceModelKind::invalid;
            if (ends_in(part, ".stl")) return SliceModelKind::stl;
            if (ends_in(part, ".3mf") && !ends_in(part, ".gcode.3mf")) return SliceModelKind::project;
            return SliceModelKind::invalid;
        }
        model.remove_prefix(end + 1);
    }
}

const char* snapshot_slicer_model(const fs::path& inbox, std::string_view model, const fs::path& workspace,
                                  Clock::time_point deadline, const std::atomic<bool>& cancelled) {
    const Budget budget{deadline, cancelled};
    if (budget.stopped()) return deadline_error;
    const auto kind = slice_model_kind(model);
    if (kind == SliceModelKind::invalid) return invalid_model;
    try {
        const auto* result = snapshot(inbox, model, workspace, kind, budget);
        return result && budget.stopped() ? deadline_error : result;
    } catch (...) {
        return budget.stopped() ? deadline_error : workspace_error;
    }
}

std::string slicer_abi_path(const fs::path& path) {
    const auto& native = path.native();
    if (native.empty() || native.find(fs::path::value_type{}) != fs::path::string_type::npos) return {};
#ifdef _WIN32
    if (native.size() > max_native_path) return {};
    const auto code_page = GetACP();
    const bool unicode = code_page == CP_UTF8 || code_page == 54936; // UTF-8 or GB18030.
    const DWORD flags = unicode ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS;
    BOOL used_default = FALSE;
    auto* defaulted = unicode ? nullptr : &used_default;
    const auto units = static_cast<int>(native.size());
    const auto bytes = WideCharToMultiByte(code_page, flags, native.data(), units, nullptr, 0, nullptr, defaulted);
    if (!bytes || used_default) return {};
    std::string ansi(static_cast<std::size_t>(bytes), '\0');
    if (WideCharToMultiByte(code_page, flags, native.data(), units, ansi.data(), bytes, nullptr, defaulted) != bytes ||
        used_default || ansi.find('\0') != std::string::npos) return {};
    std::wstring checked(native.size(), L'\0');
    if (MultiByteToWideChar(code_page, MB_ERR_INVALID_CHARS, ansi.data(), bytes, checked.data(), units) != units ||
        checked != native) return {};
    return ansi;
#else
    return native;
#endif
}

} // namespace bambu
