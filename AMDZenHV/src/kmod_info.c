// Kext module info for AMDZenHV.kext with unload refusal once XNU hv_traps are live.
#include <mach/mach_types.h>

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);

#define AMDZENHV_KMOD_DECL(n, v, s, t) KMOD_EXPLICIT_DECL(n, v, s, t)
__attribute__((visibility("default")))
AMDZENHV_KMOD_DECL(MODULE_NAME, MODULE_VERSION, _start, _stop)

extern int gAMDZenHVPinned;

static kern_return_t amdzenhv_stop(kmod_info_t *ki, void *data) {
    (void)ki;
    (void)data;
    return __atomic_load_n(&gAMDZenHVPinned, __ATOMIC_SEQ_CST) ? KERN_FAILURE : KERN_SUCCESS;
}

__private_extern__ kmod_start_func_t *_realmain = 0;
__private_extern__ kmod_stop_func_t *_antimain = amdzenhv_stop;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
