//
// AMDZenHV.hpp — IOService entry point for AMDZenHV.kext.
//
// Provides system-wide macOS Hypervisor.framework support on AMD Zen CPUs
// via native AMD-V (SVM) + 4-level Nested Page Tables (NPT) + Intel VMX/VMCS
// translation attached directly to XNU's hv_task_trap / hv_thread_trap / hv_callbacks.
//
// Boot-args:
//   -amdzenhvoff    Do not load / touch any hardware or kernel state
//   -amdzenhvprobe  Read-only diagnostic probe (CPUID, MSR_VM_CR, KASLR symbol check);
//                   publishes status to IORegistry and kern.amdzenhv.* without enabling SVM
//
#ifndef AMDZENHV_SERVICE_HPP
#define AMDZENHV_SERVICE_HPP

#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>

#include "KernelSyms.hpp"
#include "SvmRuntime.hpp"

class AMDZenHV : public IOService {
    OSDeclareDefaultStructors(AMDZenHV)

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    static AMDZenHV *sharedInstance();

    const char *statusString() const { return status_; }
    const svmrt::HardwareInfo &hwInfo() const { return hw_; }

private:
    void onDeferredStart(IOTimerEventSource *sender);
    void publishDiagnostics();
    void registerSysctls();
    void unregisterSysctls();

    IOWorkLoop         *workloop_   = nullptr;
    IOTimerEventSource *startTimer_ = nullptr;
    uint32_t            waitTicks_  = 0;
    bool                probeOnly_  = false;
    bool                sysctlsUp_  = false;
    bool                started_    = false;

    svmrt::HardwareInfo hw_{};
    ksyms::HvKernelSyms syms_{};
    char                status_[64]{};
    char                hwReason_[64]{};
    char                symReason_[64]{};
};

#endif // AMDZENHV_SERVICE_HPP
