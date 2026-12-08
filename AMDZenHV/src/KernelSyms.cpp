//
// KernelSyms.cpp — Safe KASLR-verified Mach-O LC_SYMTAB resolver for XNU _hv_* symbols.
//
#include "KernelSyms.hpp"

#include <IOKit/IOLib.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <string.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/vnode.h>

namespace ksyms {

namespace {

constexpr const char *kKernelPaths[] = {
    "/System/Library/Kernels/kernel",
    "/System/Library/Kernels/kernel.release",
};

constexpr size_t kMaxSymtabBytes = 4u * 1024u * 1024u;
constexpr size_t kMaxStrtabBytes = 4u * 1024u * 1024u;

bool readExact(vnode_t vp, vfs_context_t ctx, off_t off, void *buf, size_t len) {
    if (len == 0) return true;
    int resid = 0;
    int err = vn_rdwr(UIO_READ, vp, static_cast<caddr_t>(buf),
                      static_cast<int>(len), off, UIO_SYSSPACE,
                      0, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
    return (err == 0 && resid == 0);
}

void setReason(char *buf, size_t len, const char *msg) {
    if (buf && len > 0) {
        snprintf(buf, len, "%s", msg);
    }
}

bool tryResolveFromPath(const char *path, HvKernelSyms &out, char *reason, size_t reason_len) {
    vfs_context_t ctx = vfs_context_create(nullptr);
    if (!ctx) {
        setReason(reason, reason_len, "vfs_context_create-failed");
        return false;
    }

    vnode_t vp = nullptr;
    int err = vnode_open(path, FREAD, 0, 0, &vp, ctx);
    if (err != 0 || !vp) {
        vfs_context_rele(ctx);
        setReason(reason, reason_len, "kernel-open-failed");
        return false;
    }

    bool ok = false;
    uint8_t *lc_buf = nullptr;
    struct nlist_64 *syms = nullptr;
    char *strs = nullptr;
    uint32_t lc_size = 0;
    size_t sym_bytes = 0;
    size_t str_bytes = 0;

    do {
        struct mach_header_64 hdr{};
        if (!readExact(vp, ctx, 0, &hdr, sizeof(hdr))) {
            setReason(reason, reason_len, "macho-hdr-read-failed");
            break;
        }
        if (hdr.magic != MH_MAGIC_64 || hdr.sizeofcmds == 0 || hdr.sizeofcmds > 256u * 1024u) {
            setReason(reason, reason_len, "macho-hdr-invalid");
            break;
        }

        lc_size = hdr.sizeofcmds;
        lc_buf = static_cast<uint8_t *>(IOMalloc(lc_size));
        if (!lc_buf) {
            setReason(reason, reason_len, "oom-loadcmds");
            break;
        }
        if (!readExact(vp, ctx, sizeof(hdr), lc_buf, lc_size)) {
            setReason(reason, reason_len, "loadcmds-read-failed");
            break;
        }

        struct symtab_command symtab{};
        bool found_symtab = false;
        size_t pos = 0;
        for (uint32_t i = 0; i < hdr.ncmds && pos + sizeof(struct load_command) <= lc_size; ++i) {
            auto *lc = reinterpret_cast<const struct load_command *>(lc_buf + pos);
            if (lc->cmdsize < sizeof(struct load_command) || pos + lc->cmdsize > lc_size) break;
            if (lc->cmd == LC_SYMTAB && lc->cmdsize >= sizeof(struct symtab_command)) {
                memcpy(&symtab, lc, sizeof(symtab));
                found_symtab = true;
                break;
            }
            pos += lc->cmdsize;
        }
        if (!found_symtab || symtab.nsyms == 0 || symtab.strsize == 0) {
            setReason(reason, reason_len, "no-lc-symtab");
            break;
        }

        sym_bytes = static_cast<size_t>(symtab.nsyms) * sizeof(struct nlist_64);
        str_bytes = static_cast<size_t>(symtab.strsize);
        if (sym_bytes > kMaxSymtabBytes || str_bytes > kMaxStrtabBytes) {
            setReason(reason, reason_len, "symtab-too-large");
            break;
        }

        syms = static_cast<struct nlist_64 *>(IOMalloc(sym_bytes));
        strs = static_cast<char *>(IOMalloc(str_bytes));
        if (!syms || !strs) {
            setReason(reason, reason_len, "oom-symtab");
            break;
        }
        if (!readExact(vp, ctx, symtab.symoff, syms, sym_bytes) ||
            !readExact(vp, ctx, symtab.stroff, strs, str_bytes)) {
            setReason(reason, reason_len, "symtab-read-failed");
            break;
        }
        // Guarantee NUL termination at end of string table
        strs[str_bytes - 1] = '\0';

        uint64_t sym_iolog = 0;
        uint64_t sym_lck   = 0;
        uint64_t sym_avail = 0;
        uint64_t sym_get_sup = 0;
        uint64_t sym_set_traps = 0;
        uint64_t sym_rel_traps = 0;
        uint64_t sym_set_cb = 0;
        uint64_t sym_rel_cb = 0;
        uint64_t sym_set_task = 0;
        uint64_t sym_get_task = 0;
        uint64_t sym_set_thr = 0;
        uint64_t sym_get_thr = 0;
        uint64_t sym_ast = 0;
        uint64_t sym_vol = 0;
        uint64_t sym_cpu_intr = 0;

        for (uint32_t i = 0; i < symtab.nsyms; ++i) {
            const uint32_t strx = syms[i].n_un.n_strx;
            if (strx == 0 || strx >= str_bytes) continue;
            if ((syms[i].n_type & N_STAB) != 0) continue;
            const uint64_t val = syms[i].n_value;
            if (val == 0) continue;

            const char *name = strs + strx;
            if (name[0] != '_') continue;

            if (strcmp(name, "_IOLog") == 0)                      sym_iolog     = val;
            else if (strcmp(name, "_lck_mtx_lock") == 0)          sym_lck       = val;
            else if (strcmp(name, "_hv_support_available") == 0)  sym_avail     = val;
            else if (strcmp(name, "_hv_get_support") == 0)        sym_get_sup   = val;
            else if (strcmp(name, "_hv_set_traps") == 0)          sym_set_traps = val;
            else if (strcmp(name, "_hv_release_traps") == 0)      sym_rel_traps = val;
            else if (strcmp(name, "_hv_set_callbacks") == 0)      sym_set_cb    = val;
            else if (strcmp(name, "_hv_release_callbacks") == 0)  sym_rel_cb    = val;
            else if (strcmp(name, "_hv_set_task_target") == 0)    sym_set_task  = val;
            else if (strcmp(name, "_hv_get_task_target") == 0)    sym_get_task  = val;
            else if (strcmp(name, "_hv_set_thread_target") == 0)  sym_set_thr   = val;
            else if (strcmp(name, "_hv_get_thread_target") == 0)  sym_get_thr   = val;
            else if (strcmp(name, "_hv_ast_pending") == 0)        sym_ast       = val;
            else if (strcmp(name, "_hv_get_volatile_state") == 0) sym_vol       = val;
            else if (strcmp(name, "_cpu_interrupt") == 0)         sym_cpu_intr  = val;
        }

        if (!sym_iolog || !sym_lck) {
            setReason(reason, reason_len, "anchor-syms-missing");
            break;
        }

        // Compute KASLR slide from _IOLog and cross-verify against _lck_mtx_lock!
        const uint64_t live_iolog = reinterpret_cast<uint64_t>(&IOLog);
        const uint64_t live_lck   = reinterpret_cast<uint64_t>(&lck_mtx_lock);
        const int64_t slide = static_cast<int64_t>(live_iolog - sym_iolog);
        if (static_cast<uint64_t>(static_cast<int64_t>(sym_lck) + slide) != live_lck) {
            setReason(reason, reason_len, "kaslr-cross-check-mismatch");
            break;
        }

        auto apply = [slide](uint64_t addr) -> uintptr_t {
            return addr ? static_cast<uintptr_t>(static_cast<int64_t>(addr) + slide) : 0;
        };

        out.kaslr_slide          = slide;
        out.hv_get_support       = reinterpret_cast<decltype(out.hv_get_support)>(apply(sym_get_sup));
        out.hv_set_traps         = reinterpret_cast<decltype(out.hv_set_traps)>(apply(sym_set_traps));
        out.hv_release_traps     = reinterpret_cast<decltype(out.hv_release_traps)>(apply(sym_rel_traps));
        out.hv_set_callbacks     = reinterpret_cast<decltype(out.hv_set_callbacks)>(apply(sym_set_cb));
        out.hv_release_callbacks = reinterpret_cast<decltype(out.hv_release_callbacks)>(apply(sym_rel_cb));
        out.hv_set_task_target   = reinterpret_cast<decltype(out.hv_set_task_target)>(apply(sym_set_task));
        out.hv_get_task_target   = reinterpret_cast<decltype(out.hv_get_task_target)>(apply(sym_get_task));
        out.hv_set_thread_target = reinterpret_cast<decltype(out.hv_set_thread_target)>(apply(sym_set_thr));
        out.hv_get_thread_target = reinterpret_cast<decltype(out.hv_get_thread_target)>(apply(sym_get_thr));
        out.hv_ast_pending       = reinterpret_cast<decltype(out.hv_ast_pending)>(apply(sym_ast));
        out.hv_get_volatile_state= reinterpret_cast<decltype(out.hv_get_volatile_state)>(apply(sym_vol));
        out.cpu_interrupt        = reinterpret_cast<decltype(out.cpu_interrupt)>(apply(sym_cpu_intr));

        // On macOS 11+ KernelCollections (BootKernelExtensions.kc), __DATA is relocated
        // independently of __TEXT_EXEC. Extract the exact live address of _hv_support_available
        // directly from the RIP-relative load instruction inside live _hv_get_support:
        //   pushq %rbp; movq %rsp, %rbp; movl disp32(%rip), %eax; popq %rbp; retq
        //   55 48 89 e5  8b 05 <disp32>  5d c3
        // (or frameless: 8b 05 <disp32> c3). Fall back to sym_avail + slide only if unmatched.
        if (out.hv_get_support) {
            const auto *fn = reinterpret_cast<const uint8_t *>(out.hv_get_support);
            if (fn[0] == 0x55 && fn[1] == 0x48 && fn[2] == 0x89 && fn[3] == 0xe5 &&
                fn[4] == 0x8b && fn[5] == 0x05 && fn[10] == 0x5d && fn[11] == 0xc3) {
                int32_t disp = 0;
                memcpy(&disp, fn + 6, sizeof(disp));
                out.hv_support_available = reinterpret_cast<int *>(const_cast<uint8_t *>(fn + 10 + disp));
            } else if (fn[0] == 0x8b && fn[1] == 0x05 && fn[6] == 0xc3) {
                int32_t disp = 0;
                memcpy(&disp, fn + 2, sizeof(disp));
                out.hv_support_available = reinterpret_cast<int *>(const_cast<uint8_t *>(fn + 6 + disp));
            } else {
                out.hv_support_available = reinterpret_cast<int *>(apply(sym_avail));
            }
        }

        if (!out.complete()) {
            setReason(reason, reason_len, "hv-syms-incomplete");
            break;
        }

        // Sanity check: hv_get_support() must agree with *hv_support_available!
        if (out.hv_get_support() != *out.hv_support_available) {
            setReason(reason, reason_len, "hv-support-sanity-failed");
            break;
        }

        ok = true;
    } while (false);

    if (strs)   IOFree(strs, str_bytes);
    if (syms)   IOFree(syms, sym_bytes);
    if (lc_buf) IOFree(lc_buf, lc_size);
    vnode_close(vp, FREAD, ctx);
    vfs_context_rele(ctx);
    return ok;
}

} // namespace

bool resolveHvSymbols(HvKernelSyms &out, char *reason_buf, size_t reason_len) {
    out = {};
    char first_err[64] = {};
    for (size_t i = 0; i < sizeof(kKernelPaths) / sizeof(kKernelPaths[0]); ++i) {
        char cur_err[64] = {};
        if (tryResolveFromPath(kKernelPaths[i], out, cur_err, sizeof(cur_err))) {
            setReason(reason_buf, reason_len, "ok");
            return true;
        }
        // Preserve the first non-open error (e.g. sanity failure on /System/Library/Kernels/kernel)
        if (first_err[0] == '\0' || strcmp(cur_err, "kernel-open-failed") != 0) {
            snprintf(first_err, sizeof(first_err), "%s", cur_err);
        }
    }
    setReason(reason_buf, reason_len, first_err[0] ? first_err : "kernel-open-failed");
    return false;
}

} // namespace ksyms
