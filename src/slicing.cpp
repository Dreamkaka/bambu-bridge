#include "slicing.hpp"
#include "bridge.hpp"
#include "json.hpp"
#include "slicing_runtime.hpp"
#include "slicing_files.hpp"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <cmath>
#include <tuple>
#include <optional>
#include <cstdlib>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace bambu {
namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr size_t max_config = 1024 * 1024;
constexpr size_t max_catalog = 128 * 1024 * 1024;
constexpr auto catalog_deadline = std::chrono::seconds(120); // Thousands of installed profiles on slower filesystems.

bool utf8(std::string_view s) {
    for (size_t i = 0; i < s.size();) {
        auto c = static_cast<unsigned char>(s[i++]);
        if (c < 0x80) continue;
        unsigned n, cp, min;
        if (c >= 0xc2 && c <= 0xdf) { n = 1; cp = c & 31; min = 0x80; }
        else if (c >= 0xe0 && c <= 0xef) { n = 2; cp = c & 15; min = 0x800; }
        else if (c >= 0xf0 && c <= 0xf4) { n = 3; cp = c & 7; min = 0x10000; }
        else return false;
        if (s.size() - i < n) return false;
        while (n--) {
            c = static_cast<unsigned char>(s[i++]);
            if ((c & 0xc0) != 0x80) return false;
            cp = (cp << 6) | (c & 63);
        }
        if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return false;
    }
    return true;
}

bool clean(std::string_view s) {
    return utf8(s) && std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

const Json* get(const Json& obj, const char* key, Json::Kind kind) {
    const auto* val = obj.find(key);
    return val && val->kind == kind ? val : nullptr;
}

const std::string& str(const Json& obj, const char* key) {
    static const std::string empty;
    const auto* val = get(obj, key, Json::String);
    return val ? val->str : empty;
}

bool keys(const Json& obj, std::initializer_list<std::string_view> allowed) {
    if (obj.kind != Json::Object) return false;
    std::set<std::string_view> seen;
    for (const auto& kv : obj.obj) {
        if (!seen.insert(kv.first).second || (allowed.size() &&
            std::find(allowed.begin(), allowed.end(), kv.first) == allowed.end())) return false;
    }
    return true;
}

bool json_file(const fs::path& file, size_t max_bytes, Json* result) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    const auto size = in.tellg();
    if (size <= 0 || size > static_cast<std::streamoff>(max_bytes)) return false;
    std::string data(static_cast<size_t>(size), '\0');
    in.seekg(0);
    return in.read(data.data(), size) && in.peek() == EOF && utf8(data) && json_parse(data, result, true);
}

bool write_json(const fs::path& file, const Json& obj) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << json_dump(obj);
    out.close();
    return static_cast<bool>(out);
}

struct TempDir {
    fs::path path;
    ~TempDir() {
        if (path.empty()) return;
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

struct SlicerConfigError : std::runtime_error { using std::runtime_error::runtime_error; };

fs::path config_path(const Json& cfg, const char* key, bool directory, bool executable = false) {
    const auto& s = str(cfg, key);
    if (s.empty() || !clean(s)) throw SlicerConfigError(key);
    const auto p = fs::u8path(s);
    if (!p.is_absolute() || !(directory ? fs::is_directory(p) : fs::is_regular_file(p)))
        throw SlicerConfigError(key);
#ifndef _WIN32
    if (executable && access(p.c_str(), X_OK) != 0) throw SlicerConfigError(key);
#else
    (void)executable;
#endif
    return p;
}

bool ascii_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool ascii_digit(char c) { return c >= '0' && c <= '9'; }

bool dev_id_valid(std::string_view s) {
    return !s.empty() && s.size() <= 64 && std::all_of(s.begin(), s.end(), [](char c) {
        return ascii_alpha(c) || ascii_digit(c) || c == '_' || c == '-';
    });
}

bool env_key_valid(std::string_view s) {
    return !s.empty() && (ascii_alpha(s.front()) || s.front() == '_') &&
        std::all_of(s.begin() + 1, s.end(), [](char c) { return ascii_alpha(c) || ascii_digit(c) || c == '_'; });
}

bool ipv4(std::string_view s) {
    for (int i = 0; i < 4; ++i) {
        const auto sep = s.find('.');
        auto component = s.substr(0, sep);
        if ((i == 3) != (sep == s.npos) || component.empty() || component.size() > 3 ||
            (component.size() > 1 && component.front() == '0')) return false;
        unsigned n = 0;
        for (char c : component) {
            if (!ascii_digit(c)) return false;
            n = n * 10 + (c - '0');
        }
        if (n > 255) return false;
        if (i != 3) s.remove_prefix(sep + 1);
    }
    return true;
}

const std::string* nozzle_diameter(const Json& machine) {
    const auto* v = get(machine, "nozzle_diameter", Json::Array);
    if (!v || v->arr.size() != 1 || v->arr.front().kind != Json::String) return nullptr;
    const auto& s = v->arr.front().str;
    bool point = false, positive = false;
    if (s.empty() || !ascii_digit(s.front()) || !ascii_digit(s.back())) return nullptr;
    for (char c : s) {
        if (c == '.' && !point) { point = true; continue; }
        if (!ascii_digit(c)) return nullptr;
        positive |= c != '0';
    }
    return positive ? &s : nullptr;
}

bool compatible(const Json& config, std::string_view machine) {
    const auto* value = config.find("compatible_printers");
    if (!value) return false;
    if (value->kind == Json::Array)
        return value->arr.empty() || std::any_of(value->arr.begin(), value->arr.end(),
            [machine](const Json& name) { return name.kind == Json::String && name.str == machine; });
    if (value->kind != Json::String) return false;
    // The adapter already validated this vector. Decode only compatibility,
    // never round-trip the serialized configuration options through JSON.
    std::string_view text = value->str;
    if (text.empty()) return true;
    while (!text.empty()) {
        const auto start = text.find_first_not_of(" \t");
        if (start == text.npos) break;
        text.remove_prefix(start);
        if (text.front() != '"') {
            const auto sep = text.find(';');
            if (text.substr(0, sep) == machine) return true;
            if (sep == text.npos) break;
            text.remove_prefix(sep + 1);
            continue;
        }
        std::string name;
        size_t pos = 1;
        while (pos < text.size() && text[pos] != '"') {
            char c = text[pos++];
            if (c == '\\' && pos < text.size()) {
                c = text[pos++];
                if (c == 'r') c = '\r';
                else if (c == 'n') c = '\n';
            }
            name += c;
        }
        if (pos == text.size()) return false;
        if (name == machine) return true;
        const auto sep = text.find_first_not_of(" \t", pos + 1);
        if (sep == text.npos || text[sep] != ';') break;
        text.remove_prefix(sep + 1);
    }
    return false;
}

void sort_presets(Json& items) {
    const auto key = [](const Json& item) {
        return std::tie(str(item, "source"), str(item, "kind"), str(item, "name"), str(item, "id"));
    };
    std::sort(items.arr.begin(), items.arr.end(), [&](const Json& a, const Json& b) { return key(a) < key(b); });
}

struct Account {
    std::string user;
    uint64_t generation = 0;
    explicit operator bool() const { return !user.empty(); }
    bool operator==(const Account& b) const { return user == b.user && generation == b.generation; }
};

Account active_account(BambuBridge& bridge) {
    const auto generation = bridge.slicing_session_generation();
    auto user = bridge.slicing_user();
    if (generation != bridge.slicing_session_generation()) return {};
    return {std::move(user), generation};
}

Json failure(const char* code) { return Json::object().set("error", Json::s(code)); }

struct Printer {
    std::string machine;
    bool cloud = false;
    std::string ip, access_env, storage;
};


constexpr auto job_lifetime = std::chrono::minutes(30);

struct Job {
    std::string id, dev_id, model, process, filament, source;
    std::string_view state = "slicing";
    int plate = 1;
    Account owner;
    TempDir workspace;
    Json preview;
    const char* error = nullptr;
    std::optional<int> plugin_code;
    Clock::time_point expires = Clock::time_point::max();
    std::map<int, int> ams_slots;

    fs::path package() const { return workspace.path / (id + ".gcode.3mf"); }

    Json status() const {
        auto result = Json::object().set("job_id", Json::s(id)).set("state", Json::s(std::string(state)))
            .set("dev_id", Json::s(dev_id)).set("model", Json::s(model)).set("plate", Json::n(plate));
        if (!process.empty()) result.set("process_preset_id", Json::s(process)).set("filament_preset_id", Json::s(filament));
        for (const auto& field : preview.obj) result.obj.push_back(field);
        if (!source.empty()) result.set("source", Json::s(source));
        if (error) result.set("error", Json::s(error));
        if (plugin_code) result.set("plugin_code", Json::n(*plugin_code));
        return result;
    }
};

struct Inspection {
    Json result;
    const char* error = nullptr;
    bool done = false;
};

bool integer(const Json* v, double min, double max) {
    return v && v->kind == Json::Number && v->num >= min && v->num <= max && std::floor(v->num) == v->num;
}

bool job_id_valid(std::string_view s) {
    return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) {
        return ascii_digit(c) || (c >= 'a' && c <= 'f');
    });
}

const char* helper_error(const Json& reply) {
    const auto& code = str(reply, "error");
    static constexpr const char* codes[] = {"invalid_model", "invalid_project", "plate_not_found",
        "machine_mismatch", "preset_unresolved", "preset_incompatible", "slice_timeout", "slicer_failed",
        "invalid_slice_output", "workspace_error", "inspect_timeout", "invalid_arguments"};
    for (const auto* allowed : codes) if (allowed == code) return allowed;
    return nullptr;
}

struct AmsSlot {
    std::string type, color, filament_id;
};

std::string rgb(std::string_view color, bool rgba = false) {
    if (!color.empty() && color.front() == '#') color.remove_prefix(1);
    if ((color.size() != 6 && !(rgba && color.size() == 8)) ||
        color.find_first_not_of("0123456789abcdefABCDEF") != color.npos) return {};
    std::string result = "#";
    for (char c : color.substr(0, 6)) result += c >= 'a' && c <= 'f' ? c - 'a' + 'A' : c;
    return result;
}

bool material_text(std::string_view value) {
    return !value.empty() && value.size() <= 64 && clean(value) && value.find_first_not_of(' ') != value.npos;
}

bool same_type(std::string_view a, std::string_view b) {
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c; };
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
        [&](char x, char y) { return lower(x) == lower(y); });
}

std::optional<int> ams_index(const Json* value, int max) {
    if (integer(value, 0, max)) return static_cast<int>(value->num);
    if (value && value->kind == Json::String && value->str.size() == 1 &&
        value->str[0] >= '0' && value->str[0] <= '0' + max) return value->str[0] - '0';
    return {};
}

using AmsInventory = std::map<int, AmsSlot>;

bool manual_ams(const Json& inventory, AmsInventory& slots) {
    if (inventory.kind != Json::Array || inventory.arr.size() > 16) return false;
    for (const auto& row : inventory.arr) {
        const auto* slot = row.find("slot");
        const auto& type = str(row, "type");
        auto color = rgb(str(row, "color"));
        const auto& id = str(row, "filament_id");
        if (!keys(row, {"slot", "type", "color", "filament_id"}) || !integer(slot, 0, 15) ||
            !material_text(type) || (row.find("color") && color.empty()) ||
            (row.find("filament_id") && !material_text(id)) ||
            !slots.emplace(static_cast<int>(slot->num), AmsSlot{type, std::move(color), id}).second) return false;
    }
    return true;
}

bool reported_ams(const Json& report, AmsInventory& slots) {
    const auto* print = get(report, "print", Json::Object);
    const auto* ams = print ? get(*print, "ams", Json::Object) : nullptr;
    const auto* units = ams ? get(*ams, "ams", Json::Array) : nullptr;
    if (!units) return false;
    unsigned occupied = 0;
    bool has_mask = false;
    if (const auto& bits = str(*ams, "tray_exist_bits"); !bits.empty() && bits.size() <= 8) {
        has_mask = true;
        for (char c : bits) {
            unsigned digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                             c >= 'A' && c <= 'F' ? c - 'A' + 10 : 16;
            if (digit == 16) { has_mask = false; break; }
            occupied = (occupied << 4) | digit;
        }
    }
    std::set<int> seen;
    for (const auto& unit : units->arr) {
        auto index = ams_index(unit.find("id"), 3);
        const auto* trays = get(unit, "tray", Json::Array);
        if (!index || !trays) continue;
        for (const auto& tray : trays->arr) {
            auto tray_id = ams_index(tray.find("id"), 3);
            if (!tray_id) continue;
            const int slot = *index * 4 + *tray_id;
            if (!seen.insert(slot).second) return false;
            if (has_mask && !(occupied & (1u << slot))) continue;
            const auto& type = str(tray, "tray_type");
            if (!material_text(type)) continue;
            const auto& id = str(tray, "tray_info_idx");
            slots.emplace(slot, AmsSlot{type, rgb(str(tray, "tray_color"), true), material_text(id) ? id : ""});
        }
    }
    return true;
}

Json material_matches(const Json& materials, const AmsInventory& slots) {
    auto matches = Json::array();
    for (const auto& material : materials.arr) {
        auto row = material;
        auto candidates = Json::array();
        const auto color = rgb(str(material, "color"), true);
        const auto& id = str(material, "filament_id");
        for (const auto& [slot, loaded] : slots) {
            if (!same_type(str(material, "type"), loaded.type)) continue;
            const char* profile = id.empty() || loaded.filament_id.empty() ? "unknown" :
                id == loaded.filament_id ? "same" : "different";
            const char* shade = color.empty() || loaded.color.empty() ? "unknown" :
                color == loaded.color ? "same" : "different";
            candidates.arr.push_back(Json::object().set("slot", Json::n(slot))
                .set("profile_match", Json::s(profile)).set("color_match", Json::s(shade)));
        }
        // Prefer a known same profile, then an unknown profile, then a known
        // different one. Color breaks ties but never substitutes for material.
        const auto score = [](const Json& candidate) {
            const auto rank = [](const std::string& match) { return match == "same" ? 0 : match == "unknown" ? 1 : 2; };
            return std::make_tuple(rank(str(candidate, "profile_match")), rank(str(candidate, "color_match")),
                                   candidate.find("slot")->num);
        };
        std::sort(candidates.arr.begin(), candidates.arr.end(), [&](const Json& a, const Json& b) { return score(a) < score(b); });
        matches.arr.push_back(row.set("candidates", std::move(candidates)));
    }
    return matches;
}

bool valid_preview(const Json& result) {
    if (!keys(result, {"bed_type", "materials", "estimated_seconds", "filament_grams"}) ||
        str(result, "bed_type").empty() || !clean(str(result, "bed_type"))) return false;
    const auto* materials = get(result, "materials", Json::Array);
    if (!materials || materials->arr.empty()) return false;
    double previous = 0;
    for (const auto& row : materials->arr) {
        const auto* id = row.find("id");
        if (!keys(row, {"id", "type", "color", "filament_id"}) || !integer(id, previous + 1, 255) ||
            (row.find("filament_id") && (!get(row, "filament_id", Json::String) ||
             !clean(str(row, "filament_id")) || str(row, "filament_id").size() > 64)) ||
            str(row, "type").empty() || !clean(str(row, "type")) ||
            (row.find("color") && (!get(row, "color", Json::String) || !clean(str(row, "color"))))) return false;
        previous = id->num;
    }
    for (const auto* key : {"estimated_seconds", "filament_grams"})
        if (const auto* v = result.find(key); v && (v->kind != Json::Number || !std::isfinite(v->num) || v->num < 0)) return false;
    return true;
}

bool valid_inspection(const Json& result) {
    const auto* plates = get(result, "plates", Json::Array);
    if (!keys(result, {"printer_model", "nozzle_diameter", "plates"}) ||
        str(result, "printer_model").empty() || !get(result, "nozzle_diameter", Json::String) ||
        !plates || plates->arr.empty()) return false;
    double previous = 0;
    for (const auto& row : plates->arr) {
        const auto* plate = row.find("plate");
        const auto* bed = row.find("bed_type");
        if (!keys(row, {"plate", "name", "bed_type"}) || !integer(plate, previous + 1, 256) ||
            str(row, "name").empty() || !clean(str(row, "name")) ||
            !bed || (bed->kind != Json::Null && (bed->kind != Json::String || !clean(bed->str)))) return false;
        previous = plate->num;
    }
    return true;
}

bool regular_package(const fs::path& package) {
    std::error_code ec;
    const auto status = fs::symlink_status(package, ec);
    if (ec || !fs::is_regular_file(status)) return false;
    const auto bytes = fs::file_size(package, ec);
    return !ec && bytes > 0 && bytes <= 256ull * 1024 * 1024;
}

bool retain_package(const fs::path& dir, const fs::path& package) {
    if (!regular_package(package)) return false;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path() == package) continue;
        fs::remove_all(entry.path(), ec);
        if (ec) return false;
    }
    return true;
}
} // namespace

struct SlicingService::Impl {
    explicit Impl(BambuBridge& bridge) : bridge(bridge) {}
    ~Impl() { stop(); }
    BambuBridge& bridge;
    fs::path python, helper, studio, inbox, work_dir;
    Json catalog_args, catalog;
    std::map<std::string, Printer, std::less<>> printers;
    std::set<std::string> excluded_env;
    std::atomic<bool> cancelled{false};
    bool allow_cloud = false;
    Account cloud_account;
    Json cloud_presets = Json::array();
    const char* cloud_state = "not_synced";
    const char* cloud_error = nullptr;
    std::optional<int> cloud_plugin_code;
    std::mutex mutex;
    std::condition_variable wake;
    bool busy = false;
    std::function<void()> pending;
    std::thread worker;
    std::map<std::string, Job, std::less<>> jobs;

    Clock::time_point expire() {
        auto deadline = Clock::time_point::max();
        const auto now = Clock::now();
        for (auto i = jobs.begin(); i != jobs.end();) {
            if (i->second.expires <= now) i = jobs.erase(i);
            else { deadline = std::min(deadline, i->second.expires); ++i; }
        }
        return deadline;
    }

    void start() {
        worker = std::thread([this] {
            std::unique_lock<std::mutex> lock(mutex);
            for (;;) {
                const auto deadline = expire();
                if (!cancelled && !pending) {
                    if (deadline == Clock::time_point::max()) wake.wait(lock);
                    else wake.wait_until(lock, deadline);
                    continue;
                }
                if (cancelled && !pending) break;
                auto task = std::move(pending);
                pending = {};
                lock.unlock();
                task(); // Tasks translate operation failures before publishing.
                lock.lock();
            }
        });
    }

    void stop() {
        {
            std::lock_guard<std::mutex> guard(mutex);
            cancelled = true;
        }
        wake.notify_all();
        if (worker.joinable()) worker.join();
    }

    void enqueue(std::function<void()> task) {
        // Called under mutex with no work queued or running.
        pending = std::move(task);
        busy = true;
        wake.notify_one();
    }

    const Json& machine(const Printer& printer) const {
        return *catalog.find("machines")->find(printer.machine);
    }

    const char* preset(const std::string& id, const char* kind, const Printer& printer,
                       const Account& account, const Json** result) const {
        const bool cloud = id.rfind("cloud:", 0) == 0;
        if (cloud && (!account || !(account == cloud_account) ||
            account.generation != bridge.slicing_session_generation())) return "preset_unresolved";
        const auto& entries = cloud ? cloud_presets : *catalog.find("presets");
        for (const auto& row : entries.arr) {
            if (str(row, "id") != id || str(row, "kind") != kind) continue;
            auto* config = get(row, "config", Json::Object);
            if (!config) return "preset_unresolved";
            if (!compatible(*config, printer.machine)) return "preset_incompatible";
            *result = config;
            return nullptr;
        }
        return "preset_unresolved";
    }

    const char* adapter(std::string_view mode, const fs::path& dir, const Json& request,
                        Clock::time_point deadline, Json& result) const {
        if (!write_json(dir / "request.json", request)) return "workspace_error";
        const auto exit = run(dir, mode, deadline);
        if (exit == SlicerExit::timeout || Clock::now() >= deadline)
            return mode == "inspect" ? "inspect_timeout" : "slice_timeout";
        if (exit == SlicerExit::cancelled) return "slicer_failed";
        const bool parsed = json_file(dir / "response.json", max_config, &result) && result.kind == Json::Object;
        if (parsed) if (const auto* err = helper_error(result)) return err;
        if (exit != SlicerExit::ok) return "slicer_failed";
        if (!parsed || result.find("error")) return "invalid_slice_output";
        return nullptr;
    }

    void inspect(const std::string& model, const Printer& printer, Clock::time_point deadline,
                 Inspection& outcome) noexcept {
        const char* error = "workspace_error";
        Json result;
        try {
            TempDir dir{create_private_temp_dir(work_dir)};
            if (!dir.path.empty()) {
                error = snapshot_slicer_model(inbox, model, dir.path, deadline, cancelled);
                if (error && std::string_view(error) == "deadline") error = "inspect_timeout";
                if (!error) {
                    const auto request = Json::object().set("model", Json::s("model.3mf")).set("machine", machine(printer));
                    error = adapter("inspect", dir.path, request, deadline, result);
                    if (!error && !valid_inspection(result)) error = "invalid_project";
                }
            }
        } catch (...) { error = "workspace_error"; }
        if (Clock::now() >= deadline) error = "inspect_timeout";
        std::lock_guard<std::mutex> guard(mutex);
        outcome.result = std::move(result);
        outcome.error = error;
        busy = false;
        outcome.done = true;
        wake.notify_all();
    }

    void slice(Job& job, const Json& request, Clock::time_point deadline) noexcept {
        const char* error = "workspace_error";
        Json result;
        TempDir dir;
        try {
            dir.path = create_private_temp_dir(work_dir);
            if (!dir.path.empty()) {
                error = snapshot_slicer_model(inbox, job.model, dir.path, deadline, cancelled);
                if (error && std::string_view(error) == "deadline") error = "slice_timeout";
                if (!error) {
                    error = adapter("slice", dir.path, request, deadline, result);
                    if (!error && (!valid_preview(result) || !retain_package(dir.path, dir.path / (job.id + ".gcode.3mf"))))
                        error = "invalid_slice_output";
                }
            }
            if (job.owner && !(active_account(bridge) == job.owner)) error = "account_changed";
        } catch (...) { error = "workspace_error"; }
        std::lock_guard<std::mutex> guard(mutex);
        if (job.owner && job.owner.generation != bridge.slicing_session_generation()) error = "account_changed";
        if (!error) {
            job.workspace.path.swap(dir.path);
            job.preview = std::move(result);
        }
        job.error = error;
        job.state = error ? "slice_failed" : "ready";
        job.expires = Clock::now() + job_lifetime;
        busy = false;
        wake.notify_all();
    }

    void submit(Job& job, const Printer& printer, const Account& account) noexcept {
        const bool lan = job.source == "lan";
        const char* error = "workspace_error";
        std::optional<int> plugin_code;
        TempDir cleanup;
        try {
            const auto package = job.package();
            const auto file = slicer_abi_path(package);
            if (cancelled) error = "print_submit_failed";
            else if (!bridge.supports_print(lan)) error = "print_unsupported";
            else if (!file.empty() && regular_package(package)) {
                const char* access = lan ? std::getenv(printer.access_env.c_str()) : nullptr;
                if (lan && (!access || !*access || !clean(access))) error = "lan_credentials_missing";
                else {
                    const auto name = "bridge-" + job.id;
                    auto params = Json::object().set("dev_id", Json::s(job.dev_id)).set("filename", Json::s(file))
                        .set("config_filename", Json::s(file)).set("plate_index", Json::n(job.plate))
                        .set("project_name", Json::s(name)).set("task_name", Json::s(name))
                        .set("preset_name", Json::s(name + "_plate_" + std::to_string(job.plate)))
                        .set("connection_type", Json::s(job.source)).set("task_use_ams", Json::boolean(!job.ams_slots.empty()));
                    if (!job.ams_slots.empty()) {
                        auto mapping = Json::array(), details = Json::array();
                        auto used = job.ams_slots.begin();
                        for (int id = 1; id <= job.ams_slots.rbegin()->first; ++id) {
                            const bool assigned = used != job.ams_slots.end() && used->first == id;
                            const int slot = assigned ? (used++)->second : -1;
                            mapping.arr.push_back(Json::n(slot));
                            details.arr.push_back(Json::object().set("ams_id", Json::n(assigned ? slot / 4 : 255))
                                .set("slot_id", Json::n(assigned ? slot % 4 : 0)));
                        }
                        params.set("ams_mapping", Json::s(json_dump(mapping))).set("ams_mapping2", Json::s(json_dump(details)));
                    }
                    if (lan) params.set("dev_ip", Json::s(printer.ip)).set("username", Json::s("bblp"))
                        .set("password", Json::s(access)).set("use_ssl_for_ftp", Json::boolean(true))
                        .set("use_ssl_for_mqtt", Json::boolean(true)).set("try_emmc_print", Json::boolean(printer.storage == "emmc"));
                    bool changed = false;
                    error = "print_submit_failed";
                    const auto result = bridge.submit_sliced_package(lan, params, account.user,
                        [this] { return cancelled.load(); }, &changed,
                        account ? std::optional<uint64_t>(account.generation) : std::nullopt);
                    if (changed) error = "account_changed";
                    else if (result == 0) error = nullptr;
                    else {
                        plugin_code = result;
                        if (result == -26) error = "print_authorization_failed";
                    }
                }
            }
        } catch (...) { /* Keep the structured error for the failed stage. */ }
        cleanup.path.swap(job.workspace.path);
        if (!cleanup.path.empty()) {
            std::error_code ignored;
            fs::remove_all(cleanup.path, ignored);
            if (!ignored) cleanup.path.clear();
        }
        std::lock_guard<std::mutex> guard(mutex);
        job.workspace.path.swap(cleanup.path);
        job.error = error;
        job.plugin_code = plugin_code;
        job.state = error ? "submit_failed" : "submitted";
        job.expires = Clock::now() + job_lifetime;
        busy = false;
        wake.notify_all();
    }

    void clear_cloud() {
        cloud_presets.arr.clear();
        cloud_account = {};
        cloud_error = nullptr;
        cloud_plugin_code.reset();
        cloud_state = "not_synced";
    }

    void refresh(Account expected) noexcept {
        const char* error = "preset_sync_failed";
        std::optional<int> plugin_code;
        Json presets = Json::array();
        try {
            Json rows, response;
            const auto& version = str(catalog, "vendor_version");
            bool changed = false;
            if (!(active_account(bridge) == expected)) error = "account_changed";
            else if (!cancelled) {
                const auto result = bridge.fetch_cloud_presets(version, expected.user, &rows,
                    [this] { return cancelled.load(); }, &changed);
                if (changed) error = "account_changed";
                else if (result) plugin_code = result;
                else {
                    TempDir dir{create_private_temp_dir(work_dir)};
                    auto request = Json::object().set("profiles", *catalog_args.find("profiles"))
                        .set("vendor_version", Json::s(version)).set("cloud_rows", std::move(rows));
                    if (!dir.path.empty() && write_json(dir.path / "request.json", request) &&
                        run(dir.path, "catalog", Clock::now() + catalog_deadline) == SlicerExit::ok &&
                        json_file(dir.path / "response.json", max_catalog, &response) &&
                        str(response, "vendor_version") == version && get(response, "presets", Json::Array)) {
                        presets = std::move(*response.find("presets"));
                        sort_presets(presets);
                        error = nullptr;
                    }
                }
            }
            const auto current = active_account(bridge);
            if (!(current == expected)) {
                error = "account_changed";
                plugin_code.reset();
                expected = current;
            }
        } catch (...) {
            error = "preset_sync_failed";
            plugin_code.reset();
        }
        std::lock_guard<std::mutex> guard(mutex);
        clear_cloud();
        if (bridge.slicing_session_generation() != expected.generation) {
            error = "account_changed";
            expected = {};
            plugin_code.reset();
        }
        if (!cancelled) {
            cloud_account = std::move(expected);
            cloud_state = error ? "failed" : "ready";
            cloud_error = error;
            cloud_plugin_code = plugin_code;
            if (!error) cloud_presets = std::move(presets);
        }
        busy = false;
        wake.notify_all();
    }

    SlicerExit run(const fs::path& cwd, std::string_view mode, Clock::time_point deadline) const {
        return run_slicer_helper(python, helper, cwd, mode, excluded_env, deadline, cancelled);
    }
};

SlicingService::SlicingService(BambuBridge& bridge) : bridge_(bridge) {}
SlicingService::~SlicingService() { shutdown(); }

bool SlicingService::configure(const std::string& file, std::string* error) {
    if (error) error->clear();
    try {
        if (impl_) throw SlicerConfigError("already configured");
        auto p = std::make_unique<Impl>(bridge_);
        Json cfg;
        if (!clean(file) || !json_file(fs::u8path(file), max_config, &cfg) ||
            !keys(cfg, {"python", "helper", "studio", "profiles", "inbox", "printers", "user_presets",
                        "allow_cloud_presets", "work_dir"})) throw SlicerConfigError("invalid JSON configuration");
        p->python = config_path(cfg, "python", false, true);
        p->helper = config_path(cfg, "helper", false);
        p->studio = config_path(cfg, "studio", false, true);
        const auto profiles = config_path(cfg, "profiles", true);
        p->inbox = config_path(cfg, "inbox", true);
        p->catalog_args = Json::object().set("studio", Json::s(p->studio.u8string()))
                                       .set("profiles", Json::s(profiles.u8string()));
        if (cfg.find("user_presets"))
            p->catalog_args.set("user_presets", Json::s(config_path(cfg, "user_presets", true).u8string()));
        if (cfg.find("allow_cloud_presets")) {
            const auto* allow = get(cfg, "allow_cloud_presets", Json::Bool);
            if (!allow) throw SlicerConfigError("allow_cloud_presets");
            p->allow_cloud = allow->b;
        }
        if (cfg.find("work_dir")) {
            p->work_dir = config_path(cfg, "work_dir", true);
            if (!is_private_slicing_root(p->work_dir)) throw SlicerConfigError("work_dir must be private");
        }
        const auto* printers = get(cfg, "printers", Json::Object);
        if (!printers || printers->obj.empty() || !keys(*printers, {})) throw SlicerConfigError("printers");
        for (const auto& kv : printers->obj) {
            const auto& val = kv.second;
            const auto* cloud = get(val, "cloud", Json::Bool);
            const auto& machine = str(val, "machine");
            if (!dev_id_valid(kv.first) || !keys(val, {"machine", "cloud", "lan"}) ||
                !cloud || machine.empty() || !clean(machine)) throw SlicerConfigError("printers entry");
            Printer printer;
            printer.machine = machine;
            printer.cloud = cloud->b;
            if (const auto* lan = val.find("lan")) {
                if (!keys(*lan, {"dev_ip", "access_code_env", "storage"})) throw SlicerConfigError("LAN route");
                printer.ip = str(*lan, "dev_ip");
                printer.access_env = str(*lan, "access_code_env");
                printer.storage = str(*lan, "storage");
                if (!ipv4(printer.ip) || !env_key_valid(printer.access_env) ||
                    (printer.storage != "ftps" && printer.storage != "emmc")) throw SlicerConfigError("LAN route");
                p->excluded_env.insert(printer.access_env);
            } else if (!printer.cloud) throw SlicerConfigError("printer has no routes");
            p->printers.emplace(kv.first, std::move(printer));
        }

        TempDir dir{create_private_temp_dir(p->work_dir)};
        if (dir.path.empty() || !write_json(dir.path / "request.json", p->catalog_args))
            throw SlicerConfigError("workspace_error");
        const auto result = p->run(dir.path, "catalog", Clock::now() + catalog_deadline);
        if (result != SlicerExit::ok || !json_file(dir.path / "response.json", max_catalog, &p->catalog) ||
            p->catalog.find("error")) throw SlicerConfigError("Studio probe or preset catalog failed");
        const auto* machines = get(p->catalog, "machines", Json::Object);
        if (!machines || str(p->catalog, "vendor_version").empty() || !get(p->catalog, "presets", Json::Array))
            throw SlicerConfigError("invalid preset catalog");
        for (const auto& kv : p->printers) {
            const auto* machine = get(*machines, kv.second.machine.c_str(), Json::Object);
            if (!machine || str(*machine, "printer_model").empty() || !nozzle_diameter(*machine))
                throw SlicerConfigError("printer must bind a resolved single-nozzle official machine");
        }
        sort_presets(*p->catalog.find("presets"));
        p->start();
        impl_ = std::move(p);
        bridge_.set_managed_slicing(true);
        return true;
    } catch (const SlicerConfigError& e) {
        if (error) *error = e.what();
    } catch (...) {
        if (error) *error = "configuration or workspace error";
    }
    return false;
}

bool SlicingService::configured() const { return impl_ != nullptr; }
void SlicingService::shutdown() {
    if (!impl_) return;
    impl_.reset();
    bridge_.set_managed_slicing(false);
}

bool SlicingService::supports_submit() const {
    return impl_ && (bridge_.supports_print(false) || bridge_.supports_print(true));
}

bool SlicingService::supports_refresh() const {
    return impl_ && impl_->allow_cloud && bridge_.supports_cloud_presets();
}

Json SlicingService::call(std::string_view tool, const Json& args, bool* error, bool enable_control) {
    if (error) *error = false;
    auto fail = [&](const char* code) {
        if (error) *error = true;
        return failure(code);
    };
    if (!impl_ || impl_->cancelled) return fail("slicer_unavailable");
    auto& p = *impl_;
    try {
        if (tool == "submit_sliced_print") {
            if (!enable_control) return fail("print_unsupported");
            const auto& id = str(args, "job_id");
            const auto& source = str(args, "source");
            if (!keys(args, {"job_id", "source", "confirm", "ams_slots"}) || !job_id_valid(id) ||
                (source != "lan" && source != "cloud")) return fail("invalid_arguments");
            const auto* confirm = get(args, "confirm", Json::Bool);
            if (!confirm || !confirm->b) return fail("confirmation_required");
            std::map<int, int> mapping;
            const bool mapped = args.find("ams_slots") != nullptr;
            if (mapped) {
                const auto& slots = *args.find("ams_slots");
                if (!keys(slots, {})) return fail("invalid_ams_mapping");
                bool used[16]{};
                for (const auto& field : slots.obj) {
                    int material = 0;
                    if (field.first.empty() || field.first.size() > 3 || field.first.front() == '0' ||
                        !integer(&field.second, 0, 15)) return fail("invalid_ams_mapping");
                    for (char c : field.first) {
                        if (!ascii_digit(c)) return fail("invalid_ams_mapping");
                        material = material * 10 + c - '0';
                    }
                    const auto slot = static_cast<int>(field.second.num);
                    if (material > 255 || used[slot]) return fail("invalid_ams_mapping");
                    used[slot] = true;
                    mapping.emplace(material, slot);
                }
            }
            const bool lan = source == "lan";
            auto account = (!lan || p.allow_cloud) ? active_account(bridge_) : Account{};
            const bool supported = bridge_.supports_print(lan);
            std::lock_guard<std::mutex> guard(p.mutex);
            p.expire();
            auto entry = p.jobs.find(id);
            if (entry == p.jobs.end()) return fail("job_not_found");
            auto& job = entry->second;
            const bool account_current = account && account.generation == bridge_.slicing_session_generation();
            if (job.owner && (!account_current || !(job.owner == account))) return fail("account_changed");
            if (!job.source.empty()) {
                if (job.source != source || job.ams_slots != mapping || (mapped && mapping.empty()))
                    return fail("job_already_submitted");
                return job.status();
            }
            if (job.state != "ready") return fail("job_not_ready");
            const auto& printer = p.printers.at(job.dev_id);
            if (lan ? printer.ip.empty() : !printer.cloud) return fail("route_unavailable");
            if (!supported) return fail("print_unsupported");
            if (!lan && !account_current) return fail("not_logged_in");
            const auto& materials = job.preview.find("materials")->arr;
            if (!mapped) {
                if (materials.size() != 1 || materials.front().find("id")->num != 1)
                    return fail("invalid_ams_mapping");
            } else {
                if (materials.size() != mapping.size()) return fail("invalid_ams_mapping");
                for (const auto& material : materials)
                    if (!mapping.count(static_cast<int>(material.find("id")->num))) return fail("invalid_ams_mapping");
            }
            if (p.busy) return fail("busy");
            if (lan) {
                const auto* access = std::getenv(printer.access_env.c_str());
                if (!access || !*access || !clean(access)) return fail("lan_credentials_missing");
                if (!job.owner) account = {};
            }
            auto response = job.status();
            response.set("state", Json::s("submitting")).set("source", Json::s(source));
            auto route = source;
            p.enqueue([&p, job = &job, printer = &printer, account = std::move(account)] {
                p.submit(*job, *printer, account);
            });
            job.source.swap(route);
            job.ams_slots.swap(mapping);
            job.state = "submitting";
            job.expires = Clock::time_point::max();
            return response;
        }
        if (tool == "match_slicer_ams") {
            const bool by_job = args.find("job_id") != nullptr;
            const auto* inventory = args.find("inventory");
            if (!keys(args, {"job_id", "dev_id", "inventory"}) || (by_job == (args.find("dev_id") != nullptr)) ||
                (by_job ? !job_id_valid(str(args, "job_id")) : !dev_id_valid(str(args, "dev_id"))))
                return fail("invalid_arguments");
            AmsInventory slots;
            if (inventory && !manual_ams(*inventory, slots)) return fail("invalid_arguments");
            const auto account = (!inventory || p.allow_cloud) ? active_account(bridge_) : Account{};
            auto dev = str(args, "dev_id");
            Account owner;
            Json materials = Json::array();
            if (by_job) {
                std::lock_guard<std::mutex> lock(p.mutex);
                p.expire();
                const auto job = p.jobs.find(str(args, "job_id"));
                if (job == p.jobs.end()) return fail("job_not_found");
                owner = job->second.owner;
                if (owner && (!(owner == account) || owner.generation != bridge_.slicing_session_generation()))
                    return fail("job_not_found");
                if (job->second.state != "ready") return fail("job_not_ready");
                dev = job->second.dev_id;
                materials = *job->second.preview.find("materials");
            }
            const auto printer = p.printers.find(dev);
            if (printer == p.printers.end()) return fail("unknown_printer");
            if (!inventory) {
                if (!printer->second.cloud) return fail("ams_inventory_required");
                if (!account) return fail("not_logged_in");
                const auto snapshot = bridge_.printer_command(dev,
                    R"({"pushing":{"sequence_id":"0","command":"pushall","version":1,"push_target":1}})", false);
                if (!(account == active_account(bridge_))) return fail("account_changed");
                Json report;
                if (snapshot.code || snapshot.timed_out || snapshot.source != "cloud" ||
                    !json_parse(snapshot.msg, &report, true) || !reported_ams(report, slots))
                    return fail("ams_status_unavailable");
            }
            auto slot_list = Json::array();
            auto matches = material_matches(materials, slots);
            std::map<std::string_view, Json> presets_by_id;
            for (const auto& entry : slots)
                if (!entry.second.filament_id.empty()) presets_by_id.try_emplace(entry.second.filament_id, Json::array());
            {
                std::lock_guard<std::mutex> lock(p.mutex);
                if ((owner || !inventory) && account.generation != bridge_.slicing_session_generation())
                    return fail("account_changed");
                const bool cloud_visible = account && account == p.cloud_account &&
                    account.generation == bridge_.slicing_session_generation();
                auto collect = [&](const Json& catalog) {
                    for (const auto& preset : catalog.arr) {
                        if (str(preset, "kind") != "filament") continue;
                        const auto* config = get(preset, "config", Json::Object);
                        if (!config) continue;
                        const auto it = presets_by_id.find(str(*config, "filament_id"));
                        if (it != presets_by_id.end() && compatible(*config, printer->second.machine))
                            it->second.arr.push_back(Json::s(str(preset, "id")));
                    }
                };
                if (!presets_by_id.empty()) {
                    collect(*p.catalog.find("presets"));
                    if (cloud_visible) collect(p.cloud_presets);
                }
                for (const auto& [slot, loaded] : slots) {
                    auto row = Json::object().set("slot", Json::n(slot)).set("type", Json::s(loaded.type));
                    if (!loaded.color.empty()) row.set("color", Json::s(loaded.color));
                    if (!loaded.filament_id.empty()) row.set("filament_id", Json::s(loaded.filament_id));
                    const auto it = presets_by_id.find(loaded.filament_id);
                    row.set("preset_ids", it != presets_by_id.end() ? it->second : Json::array());
                    slot_list.arr.push_back(std::move(row));
                }
            }
            auto result = Json::object().set("dev_id", Json::s(dev))
                .set("inventory_source", Json::s(inventory ? "provided" : "cloud_report"))
                .set("slots", std::move(slot_list));
            if (by_job) result.set("job_id", *args.find("job_id")).set("materials", std::move(matches));
            return result;
        }
        if (tool == "sliced_job_status") {
            if (!keys(args, {"job_id"}) || !job_id_valid(str(args, "job_id"))) return fail("invalid_arguments");
            const auto account = p.allow_cloud ? active_account(bridge_) : Account{};
            std::lock_guard<std::mutex> guard(p.mutex);
            p.expire();
            auto job = p.jobs.find(str(args, "job_id"));
            if (job == p.jobs.end() || (job->second.owner && (!(job->second.owner == account) ||
                account.generation != bridge_.slicing_session_generation()))) return fail("job_not_found");
            return job->second.status();
        }
        if (tool == "list_3mf_plates" || tool == "slice_model") {
            const bool inspect = tool == "list_3mf_plates";
            if (!(inspect ? keys(args, {"dev_id", "model"}) : keys(args, {"dev_id", "model", "plate",
                "process_preset_id", "filament_preset_id", "bed_type"})) ||
                !dev_id_valid(str(args, "dev_id")) || !get(args, "model", Json::String)) return fail("invalid_arguments");
            auto printer = p.printers.find(str(args, "dev_id"));
            if (printer == p.printers.end()) return fail("unknown_printer");
            const auto& model = str(args, "model");
            const auto model_kind = clean(model) ? slice_model_kind(model) : SliceModelKind::invalid;
            const bool project = model_kind == SliceModelKind::project;
            if (model_kind == SliceModelKind::invalid || (inspect && !project)) return fail("invalid_model");
            const auto deadline = Clock::now() + (inspect ? std::chrono::seconds(15) : std::chrono::seconds(600));
            if (inspect) {
                auto outcome = std::make_shared<Inspection>();
                std::unique_lock<std::mutex> lock(p.mutex);
                p.expire();
                if (p.busy) return fail("busy");
                p.enqueue([&p, model, device = &printer->second, deadline, outcome] {
                    p.inspect(model, *device, deadline, *outcome);
                });
                if (!p.wake.wait_until(lock, deadline, [&] { return outcome->done; }))
                    return fail("inspect_timeout");
                return outcome->error ? fail(outcome->error) : std::move(outcome->result);
            }
            const auto* plate = args.find("plate");
            const auto& process = str(args, "process_preset_id");
            const auto& filament = str(args, "filament_preset_id");
            const auto& bed = str(args, "bed_type");
            if (project ? (!integer(plate, 1, 256) || args.find("process_preset_id") ||
                           args.find("filament_preset_id") || args.find("bed_type")) :
                          ((plate && !integer(plate, 1, 1)) || process.empty() || filament.empty() ||
                           bed.empty() || bed == "auto" || !clean(process) || !clean(filament) || !clean(bed)))
                return fail("invalid_arguments");
            const bool cloud = !project && (process.rfind("cloud:", 0) == 0 || filament.rfind("cloud:", 0) == 0);
            auto account = cloud ? active_account(bridge_) : Account{};
            std::lock_guard<std::mutex> lock(p.mutex);
            p.expire();
            if (p.busy) return fail("busy");
            if (p.jobs.size() >= 8) return fail("job_limit");
            const int index = plate ? static_cast<int>(plate->num) : 1;
            auto id = slicing_random_id();
            if (id.empty() || p.jobs.count(id)) return fail("workspace_error");
            auto request = Json::object().set("studio", Json::s(p.studio.u8string()))
                .set("kind", Json::s(project ? "3mf" : "stl")).set("plate", Json::n(index))
                .set("model", Json::s(project ? "model.3mf" : "model.stl"))
                .set("output", Json::s(id + ".gcode.3mf")).set("machine", p.machine(printer->second));
            if (!project) {
                const Json *selected_process = nullptr, *selected_filament = nullptr;
                if (auto e = p.preset(process, "process", printer->second, account, &selected_process)) return fail(e);
                if (auto e = p.preset(filament, "filament", printer->second, account, &selected_filament)) return fail(e);
                request.set("process", *selected_process).set("filament", *selected_filament).set("bed_type", Json::s(bed));
            }
            Job job;
            job.id = id;
            job.dev_id = printer->first;
            job.model = model;
            job.plate = index;
            job.process = process;
            job.filament = filament;
            job.owner = std::move(account);
            auto response = Json::object().set("job_id", Json::s(id)).set("state", Json::s("slicing"));
            auto it = p.jobs.emplace(id, std::move(job)).first;
            try {
                p.enqueue([&p, job = &it->second, request = std::move(request), deadline] {
                    p.slice(*job, request, deadline);
                });
            } catch (...) { p.jobs.erase(it); throw; }
            return response;
        }
        if (tool == "refresh_slicer_presets") {
            if (args.kind != Json::Object || !args.obj.empty()) return fail("invalid_arguments");
            if (!supports_refresh()) return fail("slicer_unavailable");
            auto account = active_account(bridge_);
            if (!account) return fail("not_logged_in");
            std::lock_guard<std::mutex> guard(p.mutex);
            if (p.cancelled) return fail("slicer_unavailable");
            if (p.cloud_state == std::string_view("refreshing"))
                return Json::object().set("cloud_state", Json::s("refreshing"));
            if (p.busy) return fail("busy");
            p.enqueue([&p, account = std::move(account)]() mutable { p.refresh(std::move(account)); });
            p.clear_cloud();
            p.cloud_state = "refreshing";
            return Json::object().set("cloud_state", Json::s("refreshing"));
        }
        if (tool != "list_slicer_presets" || !keys(args, {"dev_id", "source", "kind", "offset"}) ||
            !dev_id_valid(str(args, "dev_id"))) return fail("invalid_arguments");
        const auto& source = str(args, "source");
        const auto& kind = str(args, "kind");
        if ((args.find("source") && source != "official" && source != "local" && source != "cloud") ||
            (args.find("kind") && kind != "process" && kind != "filament")) return fail("invalid_arguments");
        uint64_t offset = 0;
        if (const auto* value = args.find("offset")) {
            if (value->kind != Json::Number || !std::isfinite(value->num) || value->num < 0 ||
                value->num > 9007199254740991.0 || std::floor(value->num) != value->num) return fail("invalid_arguments");
            offset = static_cast<uint64_t>(value->num);
        }
        auto printer = p.printers.find(str(args, "dev_id"));
        if (printer == p.printers.end()) return fail("unknown_printer");
        const auto& machine = p.machine(printer->second);
        const bool sync_supported = supports_refresh();
        const auto account = sync_supported ? active_account(bridge_) : Account{};
        std::lock_guard<std::mutex> guard(p.mutex);
        if (p.cloud_account && (!(p.cloud_account == account) ||
            p.cloud_account.generation != bridge_.slicing_session_generation())) p.clear_cloud();
        const std::string_view state = !p.allow_cloud ? "disabled" : !sync_supported ? "unsupported" :
            !account ? "not_logged_in" : p.cloud_state;
        auto result = Json::object().set("machine", Json::s(printer->second.machine))
            .set("printer_model", *machine.find("printer_model"))
            .set("nozzle_diameter", Json::s(*nozzle_diameter(machine)))
            .set("cloud_state", Json::s(std::string(state)));
        auto routes = Json::array();
        if (enable_control && printer->second.cloud && bridge_.supports_print(false)) routes.arr.push_back(Json::s("cloud"));
        if (enable_control && !printer->second.ip.empty() && bridge_.supports_print(true)) routes.arr.push_back(Json::s("lan"));
        result.set("print_sources", std::move(routes));
        if (state == "failed" && p.cloud_error) {
            result.set("cloud_error", Json::s(p.cloud_error));
            if (p.cloud_plugin_code) result.set("plugin_code", Json::n(*p.cloud_plugin_code));
        }
        uint64_t seen = 0;
        auto page = Json::array();
        bool more = false;
        auto list = [&](const Json& entries) {
            for (const auto& row : entries.arr) {
                if ((!source.empty() && str(row, "source") != source) ||
                    (!kind.empty() && str(row, "kind") != kind)) continue;
                if (seen++ < offset) continue;
                if (page.arr.size() == 50) { more = true; break; }
                const auto* config = get(row, "config", Json::Object);
                const bool available = config && compatible(*config, printer->second.machine);
                auto item = Json::object().set("id", Json::s(str(row, "id")))
                    .set("source", Json::s(str(row, "source"))).set("kind", Json::s(str(row, "kind")))
                    .set("name", Json::s(str(row, "name"))).set("available", Json::boolean(available));
                if (!available) {
                    const auto& reason = str(row, "reason");
                    item.set("reason", Json::s(config ? "preset_incompatible" :
                        reason == "preset_detail_unavailable" ? "preset_detail_unavailable" : "preset_unresolved"));
                }
                page.arr.push_back(std::move(item));
            }
        };
        if (state == "ready") list(p.cloud_presets);
        if (!more && source != "cloud") list(*p.catalog.find("presets"));
        if (more) result.set("next_offset", Json::n(static_cast<double>(offset + 50)));
        return result.set("items", std::move(page));
    } catch (...) {
        return fail("workspace_error");
    }
}

} // namespace bambu
