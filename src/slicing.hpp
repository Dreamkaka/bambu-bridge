#ifndef BAMBU_BRIDGE_SLICING_HPP
#define BAMBU_BRIDGE_SLICING_HPP

#include <memory>
#include <string>
#include <string_view>

namespace bambu {

class BambuBridge;
struct Json;

class SlicingService {
public:
    explicit SlicingService(BambuBridge& bridge);
    ~SlicingService();
    SlicingService(const SlicingService&) = delete;
    SlicingService& operator=(const SlicingService&) = delete;

    bool configure(const std::string& config_path, std::string* error);
    bool supports_refresh() const;
    bool supports_submit() const;
    Json call(std::string_view tool, const Json& args, bool* error, bool enable_control);
    bool configured() const;
    void shutdown();

private:
    struct Impl;
    BambuBridge& bridge_;
    std::unique_ptr<Impl> impl_;
};

} // namespace bambu
#endif
