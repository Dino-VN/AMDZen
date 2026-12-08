//
// AMDZenHV.cpp — IOService lifecycle, deferred AppleHV handoff, IORegistry & sysctls.
//
#include "AMDZenHV.hpp"

#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/sysctl.h>

#define LOG(fmt, ...) IOLog("AMDZenHV: " fmt "\n", ##__VA_ARGS__)

OSDefineMetaClassAndStructors(AMDZenHV, IOService)

extern "C" int gAMDZenHVPinned;
int gAMDZenHVPinned = 0;

namespace {

AMDZenHV *gInstance = nullptr;

// Wait up to 15 seconds (30 * 500 ms) for AppleHV and VFS root to finish publishing
// before resolving /System/Library/Kernels/kernel and taking over hv_traps.
constexpr uint32_t kStartPollMs   = 500;
constexpr uint32_t kMaxWaitTicks  = 30;

// ===========================================================================
// Sysctl tree: kern.amdzenhv.*
// ===========================================================================
static int sysctlStatus(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    (void)oidp; (void)arg1; (void)arg2;
    const char *s = gInstance ? gInstance->statusString() : "unloaded";
    return SYSCTL_OUT(req, s, strlen(s) + 1);
}

enum StatField : int {
    kStatSvmRev = 1,
    kStatNasid,
    kStatVmCr,
    kStatActiveVms,
    kStatActiveVcpus,
    kStatExitsTotal,
    kStatExitsNpf,
    kStatExitsIo,
    kStatExitsMsr,
    kStatExitsCpuid,
    kStatExitsIntr,
    kStatExitsHlt,
    kStatExitsInvalid,
};

static int sysctlU64(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    (void)oidp; (void)arg1;
    uint64_t val = 0;
    svmrt::RuntimeStats st{};
    svmrt::getStats(st);
    const svmrt::HardwareInfo hw = gInstance ? gInstance->hwInfo() : svmrt::HardwareInfo{};
    switch (static_cast<StatField>(arg2)) {
    case kStatSvmRev:       val = hw.svm_rev; break;
    case kStatNasid:        val = hw.nasid; break;
    case kStatVmCr:         val = hw.vm_cr_raw; break;
    case kStatActiveVms:    val = st.active_vms; break;
    case kStatActiveVcpus:  val = st.active_vcpus; break;
    case kStatExitsTotal:   val = st.vmexits_total; break;
    case kStatExitsNpf:     val = st.vmexits_npf; break;
    case kStatExitsIo:      val = st.vmexits_io; break;
    case kStatExitsMsr:     val = st.vmexits_msr; break;
    case kStatExitsCpuid:   val = st.vmexits_cpuid; break;
    case kStatExitsIntr:    val = st.vmexits_intr; break;
    case kStatExitsHlt:     val = st.vmexits_hlt; break;
    case kStatExitsInvalid: val = st.vmexits_invalid; break;
    }
    return SYSCTL_OUT(req, &val, sizeof(val));
}

SYSCTL_NODE(_kern, OID_AUTO, amdzenhv, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "AMDZenHV SVM hypervisor");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlStatus, "A", "AMDZenHV status");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, svm_rev, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatSvmRev, sysctlU64, "Q", "AMD SVM revision");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, nasid, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatNasid, sysctlU64, "Q", "Number of hardware ASIDs");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, vm_cr, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatVmCr, sysctlU64, "Q", "MSR_VM_CR (0xC001_0114) raw value");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, active_vms, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatActiveVms, sysctlU64, "Q", "Active VMs");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, active_vcpus, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatActiveVcpus, sysctlU64, "Q", "Active vCPUs");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, vmexits_total, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatExitsTotal, sysctlU64, "Q", "Total VM-exits");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, vmexits_npf, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatExitsNpf, sysctlU64, "Q", "Nested Page Fault exits");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, vmexits_io, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatExitsIo, sysctlU64, "Q", "Port I/O exits");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, vmexits_msr, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatExitsMsr, sysctlU64, "Q", "MSR exits");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, vmexits_cpuid, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatExitsCpuid, sysctlU64, "Q", "CPUID exits");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, vmexits_intr, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatExitsIntr, sysctlU64, "Q", "External interrupt exits");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, vmexits_hlt, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatExitsHlt, sysctlU64, "Q", "HLT exits");
SYSCTL_PROC(_kern_amdzenhv, OID_AUTO, vmexits_invalid, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, kStatExitsInvalid, sysctlU64, "Q", "VMEXIT_INVALID failures");

bool isAppleHvPublished() {
    OSDictionary *match = IOService::serviceMatching("AppleHV");
    if (!match) return false;
    IOService *svc = IOService::copyMatchingService(match);
    match->release();
    if (!svc) return false;
    svc->release();
    return true;
}

} // namespace

AMDZenHV *AMDZenHV::sharedInstance() {
    return gInstance;
}

IOService *AMDZenHV::probe(IOService *provider, SInt32 *score) {
    if (!IOService::probe(provider, score)) return nullptr;
    int flag = 0;
    if (PE_parse_boot_argn("-amdzenhvoff", &flag, sizeof(flag))) {
        LOG("disabled by -amdzenhvoff");
        return nullptr;
    }
    return this;
}

bool AMDZenHV::start(IOService *provider) {
    if (!IOService::start(provider)) return false;

    int flag = 0;
    probeOnly_ = PE_parse_boot_argn("-amdzenhvprobe", &flag, sizeof(flag));
    snprintf(status_, sizeof(status_), "%s", "initializing");
    snprintf(hwReason_, sizeof(hwReason_), "%s", "pending");
    snprintf(symReason_, sizeof(symReason_), "%s", "pending");

    gInstance = this;
    registerSysctls();

    workloop_ = IOWorkLoop::workLoop();
    if (!workloop_) {
        snprintf(status_, sizeof(status_), "%s", "no-workloop");
        publishDiagnostics();
        return false;
    }

    startTimer_ = IOTimerEventSource::timerEventSource(
        this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &AMDZenHV::onDeferredStart));
    if (!startTimer_ || workloop_->addEventSource(startTimer_) != kIOReturnSuccess) {
        snprintf(status_, sizeof(status_), "%s", "no-timer");
        publishDiagnostics();
        return false;
    }

    registerService();
    startTimer_->setTimeoutMS(kStartPollMs);
    LOG("started (%s mode), waiting for root VFS & AppleHV handoff",
        probeOnly_ ? "read-only probe" : "active SVM");
    return true;
}

void AMDZenHV::onDeferredStart(IOTimerEventSource *sender) {
    if (started_) return;
    waitTicks_++;

    // Wait for AppleHV to finish publishing (or up to 10 ticks) so we don't race its start().
    if (waitTicks_ < 10 && !isAppleHvPublished()) {
        sender->setTimeoutMS(kStartPollMs);
        return;
    }

    // Attempt XNU symbol resolution from /System/Library/Kernels/kernel (root VFS may mount slightly late).
    if (!ksyms::resolveHvSymbols(syms_, symReason_, sizeof(symReason_))) {
        if (waitTicks_ < kMaxWaitTicks && strcmp(symReason_, "kernel-open-failed") == 0) {
            sender->setTimeoutMS(kStartPollMs);
            return;
        }
        snprintf(status_, sizeof(status_), "sym-error:%s", symReason_);
        LOG("kernel symbol resolution failed: %s", symReason_);
        publishDiagnostics();
        started_ = true;
        return;
    }

    // Probe AMD SVM CPUID + MSR_VM_CR across all online CPUs
    const bool hw_ok = svmrt::probeHardware(hw_, hwReason_, sizeof(hwReason_));
    LOG("probe: amd=%d svm=%d rev=%u nasid=%u np=%d decode=%d xsave=%d vm_cr=0x%llx (%s)",
        hw_.is_amd, hw_.has_svm, hw_.svm_rev, hw_.nasid, hw_.has_np,
        hw_.has_decode_assist, hw_.has_xsave,
        static_cast<unsigned long long>(hw_.vm_cr_raw), hwReason_);

    if (!hw_ok) {
        snprintf(status_, sizeof(status_), "hw-blocked:%s", hwReason_);
        publishDiagnostics();
        started_ = true;
        return;
    }

    if (probeOnly_) {
        snprintf(status_, sizeof(status_), "%s", "probe-ok");
        LOG("probe-only mode (-amdzenhvprobe): hardware & XNU symbols verified; SVM not activated");
        publishDiagnostics();
        started_ = true;
        return;
    }

    // Pin module permanently BEFORE registering XNU traps/callbacks so XNU never calls into unloaded code.
    __atomic_store_n(&gAMDZenHVPinned, 1, __ATOMIC_SEQ_CST);

    char rtReason[64] = {};
    if (!svmrt::startRuntime(hw_, syms_, rtReason, sizeof(rtReason))) {
        __atomic_store_n(&gAMDZenHVPinned, 0, __ATOMIC_SEQ_CST);
        snprintf(status_, sizeof(status_), "rt-error:%s", rtReason);
        LOG("failed to start SVM runtime: %s", rtReason);
        publishDiagnostics();
        started_ = true;
        return;
    }

    snprintf(status_, sizeof(status_), "%s", "active");
    LOG("AMD-V (SVM) native Hypervisor.framework active on %u CPUs (NASID=%u, kern.hv_support=1)",
        hw_.ncpus, hw_.nasid);
    publishDiagnostics();
    started_ = true;
}

void AMDZenHV::publishDiagnostics() {
    setProperty("Status", status_);
    setProperty("HWReason", hwReason_);
    setProperty("SymReason", symReason_);
    setProperty("ProbeOnly", probeOnly_);

    OSDictionary *dict = OSDictionary::withCapacity(12);
    if (!dict) return;

    auto setU64 = [dict](const char *k, uint64_t v) {
        if (OSNumber *n = OSNumber::withNumber(v, 64)) {
            dict->setObject(k, n);
            n->release();
        }
    };
    auto setBool = [dict](const char *k, bool v) {
        dict->setObject(k, v ? kOSBooleanTrue : kOSBooleanFalse);
    };

    setBool("IsAMD", hw_.is_amd);
    setBool("HasSVM", hw_.has_svm);
    setBool("HasNP", hw_.has_np);
    setBool("HasFlushByAsid", hw_.has_flush_by_asid);
    setBool("HasDecodeAssists", hw_.has_decode_assist);
    setBool("HasXSAVE", hw_.has_xsave);
    setBool("SvmDisabledInBios", hw_.svm_disabled_bios);
    setU64("SvmRev", hw_.svm_rev);
    setU64("NASID", hw_.nasid);
    setU64("SvmFeatures", hw_.svm_features);
    setU64("VM_CR", hw_.vm_cr_raw);
    setU64("HostXCR0", hw_.host_xcr0);
    setU64("CPUs", hw_.ncpus);
    setU64("KaslrSlide", static_cast<uint64_t>(syms_.kaslr_slide));

    setProperty("SVMInfo", dict);
    dict->release();
}

void AMDZenHV::registerSysctls() {
    if (sysctlsUp_) return;
    sysctl_register_oid(&sysctl__kern_amdzenhv);
    sysctl_register_oid(&sysctl__kern_amdzenhv_status);
    sysctl_register_oid(&sysctl__kern_amdzenhv_svm_rev);
    sysctl_register_oid(&sysctl__kern_amdzenhv_nasid);
    sysctl_register_oid(&sysctl__kern_amdzenhv_vm_cr);
    sysctl_register_oid(&sysctl__kern_amdzenhv_active_vms);
    sysctl_register_oid(&sysctl__kern_amdzenhv_active_vcpus);
    sysctl_register_oid(&sysctl__kern_amdzenhv_vmexits_total);
    sysctl_register_oid(&sysctl__kern_amdzenhv_vmexits_npf);
    sysctl_register_oid(&sysctl__kern_amdzenhv_vmexits_io);
    sysctl_register_oid(&sysctl__kern_amdzenhv_vmexits_msr);
    sysctl_register_oid(&sysctl__kern_amdzenhv_vmexits_cpuid);
    sysctl_register_oid(&sysctl__kern_amdzenhv_vmexits_intr);
    sysctl_register_oid(&sysctl__kern_amdzenhv_vmexits_hlt);
    sysctl_register_oid(&sysctl__kern_amdzenhv_vmexits_invalid);
    sysctlsUp_ = true;
}

void AMDZenHV::unregisterSysctls() {
    if (!sysctlsUp_) return;
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_vmexits_invalid);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_vmexits_hlt);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_vmexits_intr);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_vmexits_cpuid);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_vmexits_msr);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_vmexits_io);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_vmexits_npf);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_vmexits_total);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_active_vcpus);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_active_vms);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_vm_cr);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_nasid);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_svm_rev);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv_status);
    sysctl_unregister_oid(&sysctl__kern_amdzenhv);
    sysctlsUp_ = false;
}

void AMDZenHV::stop(IOService *provider) {
    if (startTimer_) {
        startTimer_->cancelTimeout();
        if (workloop_) workloop_->removeEventSource(startTimer_);
        startTimer_->release();
        startTimer_ = nullptr;
    }
    if (workloop_) {
        workloop_->release();
        workloop_ = nullptr;
    }
    if (!svmrt::isRegistered()) {
        unregisterSysctls();
        if (gInstance == this) gInstance = nullptr;
    }
    IOService::stop(provider);
}

void AMDZenHV::free() {
    IOService::free();
}
