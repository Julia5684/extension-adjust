#ifndef ADJUST_REVENUE_H
#define ADJUST_REVENUE_H
#include <map>
#include <string>
#include <cstdio>

namespace dmAdjust {
// Serialized by the bridge mutex, including transitions on the UI thread.
// Only "retry" permits another attempt. An expired queued task cannot claim
// the slot of its successor because the complete command must match.
class RevenueLedger {
    struct Receipt {
        std::string command;
        std::string state;
        int attempt;
        double deadline;
        double retainUntil;
    };
    std::map<std::string, Receipt> entries;
    // Cancelled tasks still occupy the platform queue until its thread drains.
    std::map<std::string, size_t> pending;
    size_t pendingBytes = 0;
    double sweepAt = 0;
    unsigned revision = 0;
public:
    enum Result { SEND, KNOWN, FULL, EXPIRED, QUEUE_FULL };
    // A single status read can reveal that another slot became reclaimable.
    unsigned Revision() const { return revision; }
    static std::string Command(const std::string& id, int attempt) {
        char suffix[24];
        snprintf(suffix, sizeof(suffix), ":%d", attempt);
        return "revenue:" + id + suffix;
    }
    Result Reserve(const std::string& id, int attempt, double now, double deadline = 0, size_t bytes = 0) {
        if (!deadline || deadline > now + 1800) deadline = now + 1800;
        if (!(deadline > now)) return EXPIRED;
        if (now >= sweepAt) {
            for (auto it = entries.begin(); it != entries.end();) {
                if (it->second.retainUntil <= now && it->second.state != "calling") it = entries.erase(it);
                else ++it;
            }
            sweepAt = now + 10;
        }
        auto it = entries.find(id);
        if (it != entries.end()) {
            if (it->second.state != "retry" || attempt <= it->second.attempt) return KNOWN;
            if (it->second.deadline < deadline) deadline = it->second.deadline;
            if (deadline <= now) return EXPIRED;
        } else if (entries.size() >= 4096) return FULL;
        const std::string command = Command(id, attempt);
        if (pending.count(command)) return FULL;
        // No receipt has been registered. Lua can reuse this attempt as
        // soon as the UI thread drains work, including cancelled tasks.
        if (pending.size() >= 256 || bytes > 1024 * 1024 - pendingBytes) return QUEUE_FULL;
        entries[id] = Receipt{command, "queued", attempt, deadline, now + 1800};
        pending[command] = bytes;
        pendingBytes += bytes;
        return SEND;
    }
    bool Transition(const std::string& command, const std::string& state, double now) {
        if (command.size() < 42 || command.compare(0, 8, "revenue:") != 0) return false;
        auto queued = pending.find(command);
        if (queued != pending.end()) {
            pendingBytes -= queued->second;
            pending.erase(queued);
        }
        auto it = entries.find(command.substr(8, 32));
        if (it == entries.end() || it->second.command != command) return false;
        Receipt& r = it->second;
        if (r.state == "queued") {
            if (state != "calling" && state != "invalid" && state != "retry") return false;
            if (now >= r.deadline) { r.state = "cancelled"; ++revision; return false; }
        } else if (r.state != "calling" || (state != "completed" && state != "unknown")) return false;
        r.state = state;
        if (state != "calling") ++revision;
        if (state == "completed" || state == "unknown") r.retainUntil = now + 1800;
        return true;
    }
    std::string Status(const std::string& id, int attempt, bool cancel) {
        auto it = entries.find(id);
        if (it == entries.end()) return "unknown";
        Receipt& r = it->second;
        if (r.attempt != attempt && r.state != "completed") return "unknown";
        if (cancel && r.state == "queued") { r.state = "cancelled"; ++revision; }
        return r.state;
    }
    void CancelQueued(const std::map<std::string, int>& attempts) {
        for (const auto& attempt : attempts) Status(attempt.first, attempt.second, true);
    }
    void CancelQueued() {
        for (auto& entry : entries)
            if (entry.second.state == "queued") { entry.second.state = "cancelled"; ++revision; }
    }
};
}
#endif
