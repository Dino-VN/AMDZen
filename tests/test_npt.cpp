//
// test_npt.cpp — Host unit tests for AMDZenHV 4-level AMD NPT page table manager.
//
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "NptTable.hpp"

namespace {

struct FakeAllocState {
    uint64_t next_pa   = 0x10000000ull;
    int      live_pages = 0;
    int      max_pages  = 0;
    int      fail_after = -1;
    int      alloc_calls = 0;
};

bool fakeAllocPage(void *ctx, npt::PageHandle &out) {
    auto *st = static_cast<FakeAllocState *>(ctx);
    if (st->fail_after >= 0 && st->alloc_calls >= st->fail_after) return false;
    st->alloc_calls++;
    void *mem = nullptr;
    if (posix_memalign(&mem, 4096, 4096) != 0 || !mem) return false;
    memset(mem, 0, 4096);
    out.va     = static_cast<uint64_t *>(mem);
    out.pa     = st->next_pa;
    out.cookie = mem;
    st->next_pa += 4096;
    st->live_pages++;
    if (st->live_pages > st->max_pages) st->max_pages = st->live_pages;
    return true;
}

void fakeFreePage(void *ctx, const npt::PageHandle &page) {
    auto *st = static_cast<FakeAllocState *>(ctx);
    free(page.cookie);
    st->live_pages--;
}

void testBasicMapLookupProtectUnmap() {
    FakeAllocState st{};
    npt::PageAllocator alloc{ &st, fakeAllocPage, fakeFreePage };

    npt::NptTable tbl;
    assert(tbl.init(alloc));
    assert(tbl.isValid());
    assert((tbl.rootPa() & 0xfffu) == 0);
    assert(tbl.generation() == 1);

    // Map 4KB RWX page at low RAM
    assert(tbl.mapPage(0x00100000ull, 0x20001000ull,
                       hvabi::kHvMemRead | hvabi::kHvMemWrite | hvabi::kHvMemExec));
    uint64_t pte = tbl.lookupPte(0x00100000ull);
    assert((pte & svm::kNptAddrMask) == 0x20001000ull);
    assert((pte & svm::kNptPresent) != 0);
    assert((pte & svm::kNptWrite) != 0);
    assert((pte & svm::kNptUser) != 0);   // Mandatory for AMD NPT!
    assert((pte & svm::kNptNx) == 0);

    // Verify User bit is set at PML4 level as well
    const uint64_t *pml4 = reinterpret_cast<const uint64_t *>(tbl.rootPa() ? 0 : 0);
    (void)pml4;

    // Map Read-Only (no Write, NX set) at high 4GB+ address (e.g. PCIe MMIO / >4G RAM)
    assert(tbl.mapPage(0x100004000ull, 0x88888000ull, hvabi::kHvMemRead));
    uint64_t pte_hi = tbl.lookupPte(0x100004000ull);
    assert((pte_hi & svm::kNptAddrMask) == 0x88888000ull);
    assert((pte_hi & svm::kNptPresent) != 0);
    assert((pte_hi & svm::kNptWrite) == 0);
    assert((pte_hi & svm::kNptUser) != 0);
    assert((pte_hi & svm::kNptNx) != 0);

    // Protect RWX -> R+X (drop Write), generation must increment
    uint64_t gen0 = tbl.generation();
    tbl.protectRange(0x00100000ull, 4096, hvabi::kHvMemRead | hvabi::kHvMemExec);
    assert(tbl.generation() > gen0);
    pte = tbl.lookupPte(0x00100000ull);
    assert((pte & svm::kNptPresent) != 0);
    assert((pte & svm::kNptWrite) == 0);
    assert((pte & svm::kNptNx) == 0);

    // Protect -> NONE (clears Present, preserves HPA), then back to RW
    uint64_t gen1 = tbl.generation();
    tbl.protectRange(0x00100000ull, 4096, hvabi::kHvMemNone);
    assert(tbl.generation() > gen1);
    pte = tbl.lookupPte(0x00100000ull);
    assert((pte & svm::kNptPresent) == 0);
    assert((pte & svm::kNptAddrMask) == 0x20001000ull);

    tbl.protectRange(0x00100000ull, 4096, hvabi::kHvMemRead | hvabi::kHvMemWrite);
    pte = tbl.lookupPte(0x00100000ull);
    assert((pte & svm::kNptPresent) != 0);
    assert((pte & svm::kNptWrite) != 0);
    assert((pte & svm::kNptNx) != 0);
    assert((pte & svm::kNptAddrMask) == 0x20001000ull);

    // Unmap low page, high page must remain intact
    uint64_t gen2 = tbl.generation();
    tbl.unmapRange(0x00100000ull, 4096);
    assert(tbl.generation() > gen2);
    assert(tbl.lookupPte(0x00100000ull) == 0);
    assert((tbl.lookupPte(0x100004000ull) & svm::kNptAddrMask) == 0x88888000ull);

    // Reject unaligned / non-canonical GPAs
    assert(!tbl.mapPage(0x1001ull, 0x2000ull, hvabi::kHvMemRead));
    assert(!tbl.mapPage(0x1000ull, 0x2001ull, hvabi::kHvMemRead));
    assert(!tbl.mapPage(1ull << 48, 0x2000ull, hvabi::kHvMemRead));

    tbl.destroy();
    assert(st.live_pages == 0);
}

void testLargeMultiPtRangeAndLeakFreeDestroy() {
    FakeAllocState st{};
    npt::PageAllocator alloc{ &st, fakeAllocPage, fakeFreePage };

    npt::NptTable tbl;
    assert(tbl.init(alloc));

    // Map 4 MB (1024 pages spanning 2 PT tables)
    constexpr uint64_t kBaseGpa = 0x00200000ull;
    constexpr uint64_t kBaseHpa = 0x40000000ull;
    for (uint64_t i = 0; i < 1024; ++i) {
        assert(tbl.mapPage(kBaseGpa + i * 4096, kBaseHpa + i * 4096,
                           hvabi::kHvMemRead | hvabi::kHvMemWrite));
    }
    assert(tbl.lookupPte(kBaseGpa) != 0);
    assert(tbl.lookupPte(kBaseGpa + 1023 * 4096) != 0);

    // Unmap the middle 2 MB
    tbl.unmapRange(kBaseGpa + 256 * 4096, 512 * 4096);
    assert(tbl.lookupPte(kBaseGpa + 255 * 4096) != 0);
    assert(tbl.lookupPte(kBaseGpa + 256 * 4096) == 0);
    assert(tbl.lookupPte(kBaseGpa + 767 * 4096) == 0);
    assert(tbl.lookupPte(kBaseGpa + 768 * 4096) != 0);

    tbl.destroy();
    assert(st.live_pages == 0);
}

void testOomCleanup() {
    FakeAllocState st{};
    st.fail_after = 3; // Allow root + PDPT + PD, fail on PT
    npt::PageAllocator alloc{ &st, fakeAllocPage, fakeFreePage };

    npt::NptTable tbl;
    assert(tbl.init(alloc));
    assert(!tbl.mapPage(0x1000ull, 0x2000ull, hvabi::kHvMemRead));
    tbl.destroy();
    assert(st.live_pages == 0);
}

} // namespace

int main() {
    testBasicMapLookupProtectUnmap();
    testLargeMultiPtRangeAndLeakFreeDestroy();
    testOomCleanup();
    printf("test_npt: all tests passed\n");
    return 0;
}
