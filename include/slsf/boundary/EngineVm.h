#pragma once

#include "slsf/interfaces/VmPort.h"
#include <atomic>
#include <memory>

namespace slsf::boundary {
class EngineVm final : public IVmPort {
public:
    using Probe = std::function<bool(Epoch)>;
    explicit EngineVm(Probe probe) : probe_(std::make_shared<Probe>(std::move(probe))) {}
    RequestId Submit(VmRequest request, VmCompletion completion) override;
private:
    std::shared_ptr<const Probe> probe_;
    std::atomic<std::uint64_t> next_{0};
};
}
