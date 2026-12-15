// SPDX-License-Identifier: GPL-3.0-or-later
#include "d3d_shader_preset.h"

#include <atomic>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <mutex>

namespace {

std::mutex lock;
std::string asked;
unsigned generation = 1u;
std::atomic<int> state{0};
std::vector<RecompD3dShaderParameter> published;
unsigned published_generation = 1u;
std::map<std::string, float> pending;

} // namespace

extern "C" void recomp_d3d_set_shader_preset(const char *path)
{
    std::lock_guard<std::mutex> hold(lock);
    const std::string next = path != nullptr ? path : "";
    if (next == asked) return;
    asked = next;
    ++generation;
}

extern "C" int recomp_d3d_shader_state(void)
{
    return state.load();
}

std::string recomp_d3d_shader_preset(unsigned &asked_generation)
{
    static const char *fixed = std::getenv("RECOMP_SHADER_PRESET");
    std::lock_guard<std::mutex> hold(lock);
    asked_generation = generation;
    return fixed != nullptr && fixed[0] != '\0' ? std::string(fixed) : asked;
}

void recomp_d3d_shader_report(int now)
{
    state.store(now);
}

extern "C" unsigned recomp_d3d_shader_parameters(RecompD3dShaderParameter *out, unsigned capacity, unsigned *count)
{
    std::lock_guard<std::mutex> hold(lock);
    if (count != nullptr) *count = static_cast<unsigned>(published.size());
    if (out != nullptr)
        for (unsigned i = 0u; i < capacity && i < published.size(); ++i) out[i] = published[i];
    return published_generation;
}

extern "C" int recomp_d3d_set_shader_parameter(const char *name, float value)
{
    if (name == nullptr) return 0;
    std::lock_guard<std::mutex> hold(lock);
    const bool known = std::any_of(published.begin(), published.end(),
        [&](const RecompD3dShaderParameter &p) { return std::strcmp(p.name, name) == 0; });
    if (known) pending[name] = value;
    return known ? 1 : 0;
}

void recomp_d3d_shader_publish(const std::vector<RecompD3dShaderParameter> &parameters)
{
    std::lock_guard<std::mutex> hold(lock);
    published = parameters;
    pending.clear();
    ++published_generation;
}

std::map<std::string, float> recomp_d3d_shader_take_values()
{
    std::lock_guard<std::mutex> hold(lock);
    std::map<std::string, float> taken;
    taken.swap(pending);
    return taken;
}
