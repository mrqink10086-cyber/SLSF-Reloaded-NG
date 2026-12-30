#include "slsf/integrations/PapyrusCalls.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <stdexcept>
#include <utility>

namespace slsf {

struct PapyrusCalls::Call {
    mutable std::mutex mutex;
    std::atomic<bool> delivered{false};
    RequestId id{};
    std::int64_t deadlineMs{0};
    bool hasDeadline{false};
    PapyrusCallKind terminal{PapyrusCallKind::Failed};
    Outcome onDone;
};

bool PapyrusCalls::DeliverCall(const std::shared_ptr<Call>& call,
                               PapyrusCallKind kind, Status status,
                               std::vector<VmValue> values, std::string error) {
    if (!call) {
        return false;
    }
    Outcome handler;
    {
        std::lock_guard<std::mutex> guard(call->mutex);
        if (call->delivered.load()) {
            return false;
        }
        call->delivered.store(true);
        call->terminal = kind;
        handler = std::move(call->onDone);
    }
    if (handler) {
        PapyrusCallResult result;
        result.kind = kind;
        result.status = status;
        result.values = std::move(values);
        result.error = std::move(error);
        try {
            handler(std::move(result));
        } catch (...) {
        }
    }
    return true;
}
void PapyrusCalls::VacuumDelivered() {
    calls_.erase(std::remove_if(calls_.begin(), calls_.end(),
                                [](const std::shared_ptr<Call>& call) {
                                    return !call || call->delivered.load();
                                }),
                 calls_.end());
}
PapyrusCalls::~PapyrusCalls() {
    std::vector<std::shared_ptr<Call>> pending;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        closing_ = true;
        pending.swap(calls_);
    }
    for (const auto& call : pending) {
        if (!DeliverCall(call, PapyrusCallKind::Cancelled, Status::NotReady, {},
                         "call destroyed with the owning PapyrusCalls instance")) continue;
        RequestId id;
        {
            std::lock_guard guard(call->mutex);
            id = call->id;
        }
        if (!id) continue;
        try {
            transport_.RequestCancellation(id);
        } catch (...) {
        }
    }
}
PapyrusCalls::PapyrusCalls(IVmPort& transport, EpochProbe currentEpoch,
                           PapyrusCallOptions options)
    : transport_(transport),
      epoch_(std::move(currentEpoch)),
      options_(std::move(options)) {}

RequestId PapyrusCalls::Submit(VmTargetKind target, const StableFormKey& instance,
                               std::string script, std::string function,
                               std::vector<VmValue> arguments, Outcome onDone,
                               std::optional<Epoch> expectedEpoch) {
    auto& transport = transport_;
    auto probe = epoch_;
    bool saturated = false;
    const std::shared_ptr<Call> call = std::make_shared<Call>();
    call->onDone = std::move(onDone);
    {
        std::lock_guard<std::mutex> guard(mutex_);
        VacuumDelivered();
        saturated = closing_ || (options_.maxInFlight > 0 && calls_.size() >= options_.maxInFlight);
        if (!saturated) {
            calls_.push_back(call);
            lastInstanceTarget_ = target == VmTargetKind::Instance;
            if (options_.timeoutMs > 0) {
                call->hasDeadline = true;
                call->deadlineMs = nowMs_ + options_.timeoutMs;
            }
        }
    }
    if (saturated) {
        DeliverCall(call, PapyrusCallKind::Failed, Status::Invalid, {}, "too many in-flight calls");
        return RequestId{};
    }

    Epoch submittedEpoch{};
    try {
        if (!probe) throw std::runtime_error("epoch probe unavailable");
        submittedEpoch = probe();
    } catch (...) {
        DeliverCall(call, PapyrusCallKind::Failed, Status::NotReady, {}, "epoch probe failed");
        return {};
    }

    if (expectedEpoch && *expectedEpoch != submittedEpoch) {
        DeliverCall(call, PapyrusCallKind::Stale, Status::Stale, {}, "request epoch closed before submission");
        return {};
    }
    VmRequest request;
    request.epoch = submittedEpoch;
    request.target = target;
    request.instance = instance;
    request.script = std::move(script);
    request.function = std::move(function);
    request.arguments = std::move(arguments);

    VmCompletion completion = [call, probe = std::move(probe), submittedEpoch](VmResult result) {
        PapyrusCallKind kind = PapyrusCallKind::Failed;
        Status base = result.status;
        std::vector<VmValue> values = std::move(result.values);
        std::string error = std::move(result.error);
        if (call->delivered.load()) {
            return;
        }
        if (result.status == Status::Stale) {
            kind = PapyrusCallKind::Stale;
            error = error.empty() ? "transport reported a stale result" : error;
        } else if (result.status == Status::Ready) {
            if (!probe) {
                kind = PapyrusCallKind::Failed;
                base = Status::Invalid;
                error = "epoch probe unavailable";
            } else {
                try {
                    if (result.epoch != submittedEpoch || probe() != submittedEpoch) {
                        kind = PapyrusCallKind::Stale;
                        base = Status::Stale;
                        error = "result epoch is not the current session epoch";
                    } else {
                        kind = PapyrusCallKind::Ready;
                    }
                } catch (...) {
                    base = Status::NotReady;
                    error = "epoch probe failed";
                }
            }
        }
        PapyrusCalls::DeliverCall(call, kind, base, std::move(values), std::move(error));
    };

    RequestId id{};
    if (call->delivered.load()) return {};
    try {
        id = transport.Submit(std::move(request), std::move(completion));
    } catch (...) {
        DeliverCall(call, PapyrusCallKind::Failed, Status::NotReady, {}, "VM submission failed");
        return {};
    }
    if (!id) {
        DeliverCall(call, PapyrusCallKind::Failed, Status::NotReady, {}, "VM submission rejected");
    } else {
        std::lock_guard guard(call->mutex);
        call->id = id;
    }
    return id;
}
RequestId PapyrusCalls::SubmitGlobal(std::string script, std::string function,
                                     std::vector<VmValue> arguments, Outcome onDone,
                                     std::optional<Epoch> expectedEpoch) {
    return Submit(VmTargetKind::Global, StableFormKey{}, std::move(script),
                  std::move(function), std::move(arguments), std::move(onDone), expectedEpoch);
}
bool PapyrusCalls::IsEpochCurrent(const Epoch& epoch) const noexcept {
    try { return epoch_ && epoch_() == epoch; } catch (...) { return false; }
}
Epoch PapyrusCalls::CurrentEpoch() const {
    try {
        return epoch_ ? epoch_() : Epoch{};
    } catch (...) {
        return {};
    }
}

bool PapyrusCalls::Cancel(RequestId id) {
    if (!id) return false;
    auto& transport = transport_;
    std::shared_ptr<Call> call;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        for (const auto& entry : calls_) {
            std::lock_guard entryGuard(entry->mutex);
            if (entry->id == id) {
                call = entry;
                break;
            }
        }
    }
    if (!call) {
        return false;
    }
    if (!PapyrusCalls::DeliverCall(call, PapyrusCallKind::Cancelled, Status::NotReady, {},
                                   "call cancelled")) {
        return false;
    }
    try {
        transport.RequestCancellation(id);
    } catch (...) {
    }
    return true;
}
void PapyrusCalls::Advance(std::int64_t nowMs) {
    std::vector<std::shared_ptr<Call>> expired;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (nowMs > nowMs_) {
            nowMs_ = nowMs;
        }
        for (const auto& call : calls_) {
            if (call && !call->delivered.load() && call->hasDeadline && nowMs_ >= call->deadlineMs) {
                expired.push_back(call);
            }
        }
    }
    for (const auto& call : expired) {
        PapyrusCalls::DeliverCall(call, PapyrusCallKind::TimedOut, Status::NotReady, {},
                                  "call timed out");
    }
}
std::size_t PapyrusCalls::InFlight() const {
    std::lock_guard<std::mutex> guard(mutex_);
    std::size_t count = 0;
    for (const auto& call : calls_) {
        if (call && !call->delivered.load()) {
            ++count;
        }
    }
    return count;
}
bool PapyrusCalls::LastTargetWasInstance() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return lastInstanceTarget_;
}
}
