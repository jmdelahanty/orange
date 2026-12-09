#pragma once

// Supervised external-recorder endpoints (session ids, socket paths) handed
// from the recorder lifecycle to Orange's own in-process recorder clients
// (recording_ingress, crop_and_encode_worker).
//
// These used to travel through the process environment: the lifecycle
// setenv()'d about 4 names per stream and the clients getenv()'d them. In the
// GUI the lifecycle starts on the async record-start worker thread while the
// GUI thread keeps calling getenv() for its ORANGE_* knobs; glibc setenv() may
// reallocate `environ` under a concurrent getenv(), and on 2026-12-09 that
// crashed orange-v2026.12.08.1 at a record start (SIGSEGV in getenv on the
// main thread). The recorder children never read these names (they get the
// socket path in argv), so the environment was only an in-process channel.
//
// This overlay replaces that channel: a mutex-guarded name -> value map.
// LookupEndpointSetting() returns the overlay value when one is set, else the
// real environment's value (an operator may still export these names by
// hand). Nothing here writes the process environment.

#include <cstdlib>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace orange::external_recorder {

namespace endpoint_overrides_detail {

struct Store {
    std::mutex mutex;
    std::map<std::string, std::string> values;
};

inline Store& store()
{
    static Store instance;
    return instance;
}

}  // namespace endpoint_overrides_detail

// The overlay value for `name`, if the lifecycle set one.
inline std::optional<std::string> EndpointOverride(const std::string& name)
{
    auto& s = endpoint_overrides_detail::store();
    std::lock_guard<std::mutex> lock(s.mutex);
    const auto it = s.values.find(name);
    if (it == s.values.end()) {
        return std::nullopt;
    }
    return it->second;
}

// Overlay first, then the real environment; empty when neither is set.
// Callers treat an empty result as "not set", as they did with getenv().
inline std::string LookupEndpointSetting(const std::string& name)
{
    if (auto value = EndpointOverride(name); value.has_value()) {
        return *value;
    }
    const char* env = std::getenv(name.c_str());
    return env ? std::string(env) : std::string();
}

// Sets `name` in the overlay for its lifetime and restores the previous
// overlay state (another value, or absent) on destruction. Nested overrides of
// the same name (full-frame and crop lifecycles both set the generic session
// id) unwind in reverse order, as the old setenv/unsetenv pairs did.
class ScopedEndpointOverride {
public:
    ScopedEndpointOverride(std::string name, std::string value)
        : name_(std::move(name))
    {
        if (name_.empty()) {
            return;
        }
        auto& s = endpoint_overrides_detail::store();
        std::lock_guard<std::mutex> lock(s.mutex);
        const auto it = s.values.find(name_);
        if (it != s.values.end()) {
            previous_ = it->second;
            it->second = std::move(value);
        } else {
            s.values.emplace(name_, std::move(value));
        }
        active_ = true;
    }

    ~ScopedEndpointOverride()
    {
        if (!active_) {
            return;
        }
        auto& s = endpoint_overrides_detail::store();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (previous_.has_value()) {
            s.values[name_] = std::move(*previous_);
        } else {
            s.values.erase(name_);
        }
    }

    ScopedEndpointOverride(const ScopedEndpointOverride&) = delete;
    ScopedEndpointOverride& operator=(const ScopedEndpointOverride&) = delete;

private:
    std::string name_;
    std::optional<std::string> previous_;
    bool active_ = false;
};

}  // namespace orange::external_recorder
