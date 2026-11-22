#pragma once
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if CONFIG_SPUC_OPUS_AFFINITY_PROBE
#include "opus_affinity_model.h"
namespace opus_affinity {
bool Collecting();
void SetContext(bool processor, bool testing);
class Scope {
public:
    Scope(Operation op, uint32_t src, uint32_t dst);
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    unsigned index_ = Model::kInvalid;
};
// Only called by the existing low-priority diagnostics timer, not audio tasks.
bool ReportPending();
void ReportIfSafe(bool safe);
}  // namespace opus_affinity
#endif
