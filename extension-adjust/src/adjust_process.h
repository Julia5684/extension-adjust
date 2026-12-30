#ifndef ADJUST_PROCESS_H
#define ADJUST_PROCESS_H

#include "adjust_revenue.h"
#include <cstdint>
#include <cstring>

namespace dmAdjust {
// One SDK per process, one listener per Lua context. All mutations take
// place under the native bridge mutex.
class AdjustProcess {
    enum State { COLD, STARTING, READY, REJECTED };
    State state = COLD;
    std::string binding;
public:
    enum Result { START, ATTACH_STARTING, ATTACH_READY, DUPLICATE, MISMATCH, FAILED };
    RevenueLedger revenues;
    uint32_t generation = 0;
    bool hasCallback = false;
    double startedAt = 0;
    double readySince = 0;

    Result Begin(const std::string& key, double now) {
        if (state != COLD) {
            // Unkeyed public initialize retains its original one-shot contract.
            if (key.empty()) return DUPLICATE;
            if (key != binding) return MISMATCH;
            if (state == REJECTED) return FAILED;
            return state == READY ? ATTACH_READY : ATTACH_STARTING;
        }
        binding = key;
        startedAt = now;
        state = STARTING;
        return START;
    }
    void DispatchFailed() { if (state == STARTING) state = COLD; }
    void Observe(const char* name, double now) {
        if (state != STARTING) return;
        if (std::strcmp(name, "initialized") == 0) {
            state = READY;
            readySince = now;
        } else if (std::strcmp(name, "initialization_failed") == 0) {
            state = binding.empty() ? COLD : REJECTED;
        }
    }
    bool Ready() const { return state == READY; }
    bool Started() const { return state == STARTING || state == READY; }
    void ReplaceCallback(bool present) {
        ++generation;
        hasCallback = present;
    }
    bool Detach() {
        revenues.CancelQueued();
        // A keyed owner also needs an ordered cleanup after any pending init.
        return !binding.empty() && Started();
    }
};
}
#endif
