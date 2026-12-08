//
// NptTable.cpp — Pure 4-level AMD Nested Page Table (NPT) implementation.
//
#include "NptTable.hpp"

namespace npt {

namespace {

constexpr uint64_t kNonLeafFlags = svm::kNptPresent | svm::kNptWrite | svm::kNptUser;

inline uint32_t pml4Index(uint64_t gpa) { return static_cast<uint32_t>((gpa >> 39) & 0x1ffu); }
inline uint32_t pdptIndex(uint64_t gpa) { return static_cast<uint32_t>((gpa >> 30) & 0x1ffu); }
inline uint32_t pdIndex(uint64_t gpa)   { return static_cast<uint32_t>((gpa >> 21) & 0x1ffu); }
inline uint32_t ptIndex(uint64_t gpa)   { return static_cast<uint32_t>((gpa >> 12) & 0x1ffu); }

} // namespace

NptTable::NptTable() = default;

NptTable::~NptTable() {
    destroy();
}

bool NptTable::init(const PageAllocator &alloc) {
    destroy();
    if (!alloc.allocPage || !alloc.freePage) return false;
    alloc_ = alloc;

    PageHandle root{};
    if (!alloc_.allocPage(alloc_.ctx, root) || !root.va) {
        return false;
    }
    root_ = root;
    generation_ = 1;
    node_count_ = 0;
    dir_page_count_ = 0;
    return true;
}

void NptTable::destroy() {
    if (alloc_.freePage) {
        for (uint32_t d = 0; d < dir_page_count_; ++d) {
            auto *entries = reinterpret_cast<PageHandle *>(dir_pages_[d].va);
            uint32_t start = d * kHandlesPerDirPage;
            uint32_t count = (node_count_ > start) ? (node_count_ - start) : 0;
            if (count > kHandlesPerDirPage) count = kHandlesPerDirPage;
            for (uint32_t i = 0; i < count; ++i) {
                alloc_.freePage(alloc_.ctx, entries[i]);
            }
            alloc_.freePage(alloc_.ctx, dir_pages_[d]);
        }
        if (root_.va) {
            alloc_.freePage(alloc_.ctx, root_);
        }
    }
    root_ = {};
    node_count_ = 0;
    dir_page_count_ = 0;
    generation_ = 1;
}

bool NptTable::recordNode(const PageHandle &h) {
    uint32_t dir_idx = node_count_ / kHandlesPerDirPage;
    uint32_t slot    = node_count_ % kHandlesPerDirPage;
    if (dir_idx >= kMaxDirPages) return false;

    if (dir_idx == dir_page_count_) {
        PageHandle dir{};
        if (!alloc_.allocPage(alloc_.ctx, dir) || !dir.va) return false;
        dir_pages_[dir_page_count_++] = dir;
    }
    auto *entries = reinterpret_cast<PageHandle *>(dir_pages_[dir_idx].va);
    entries[slot] = h;
    node_count_++;
    return true;
}

uint64_t *NptTable::findTableByPa(uint64_t pa) const {
    const uint64_t target = pa & svm::kNptAddrMask;
    if (target == (root_.pa & svm::kNptAddrMask)) return root_.va;

    // Scan in reverse: sequential hv_vm_map hits the most recently allocated PD/PT immediately!
    for (uint32_t d = dir_page_count_; d > 0; --d) {
        const uint32_t dir_i = d - 1;
        auto *entries = reinterpret_cast<const PageHandle *>(dir_pages_[dir_i].va);
        uint32_t start = dir_i * kHandlesPerDirPage;
        uint32_t count = (node_count_ > start) ? (node_count_ - start) : 0;
        if (count > kHandlesPerDirPage) count = kHandlesPerDirPage;
        for (uint32_t i = count; i > 0; --i) {
            if ((entries[i - 1].pa & svm::kNptAddrMask) == target) {
                return entries[i - 1].va;
            }
        }
    }
    return nullptr;
}

uint64_t *NptTable::getOrCreateChild(uint64_t *parent_va, uint32_t index) {
    uint64_t entry = parent_va[index];
    if (entry & svm::kNptPresent) {
        return findTableByPa(entry);
    }

    PageHandle child{};
    if (!alloc_.allocPage(alloc_.ctx, child) || !child.va) return nullptr;
    if (!recordNode(child)) {
        alloc_.freePage(alloc_.ctx, child);
        return nullptr;
    }

    parent_va[index] = (child.pa & svm::kNptAddrMask) | kNonLeafFlags;
    return child.va;
}

uint64_t NptTable::makeLeafPte(uint64_t hpa, uint64_t hv_flags) {
    // AMD NPT has no read-disable without clearing Present; HV_MEMORY_NONE clears Present.
    if ((hv_flags & (hvabi::kHvMemRead | hvabi::kHvMemWrite | hvabi::kHvMemExec)) == 0) {
        return 0;
    }
    uint64_t pte = (hpa & svm::kNptAddrMask) | svm::kNptPresent | svm::kNptUser | svm::kNptAccessed;
    if (hv_flags & hvabi::kHvMemWrite) {
        pte |= svm::kNptWrite | svm::kNptDirty;
    }
    if ((hv_flags & hvabi::kHvMemExec) == 0) {
        pte |= svm::kNptNx;
    }
    return pte;
}

uint64_t NptTable::updateLeafPerms(uint64_t old_pte, uint64_t hv_flags) {
    if ((old_pte & svm::kNptAddrMask) == 0 && (old_pte & svm::kNptPresent) == 0) {
        return 0;
    }
    const uint64_t hpa = old_pte & svm::kNptAddrMask;
    if ((hv_flags & (hvabi::kHvMemRead | hvabi::kHvMemWrite | hvabi::kHvMemExec)) == 0) {
        // Keep HPA in software-ignored? No: clear Present so guest gets NPF;
        // caller retains region HPA list if re-protecting back to RWX.
        // Wait: preserve HPA with Present=0 so protect(NONE)->protect(RW) works!
        return hpa;
    }
    return makeLeafPte(hpa, hv_flags);
}

bool NptTable::mapPage(uint64_t gpa, uint64_t hpa, uint64_t hv_flags) {
    if (!root_.va) return false;
    if ((gpa & 0xfffu) || (hpa & 0xfffu)) return false;
    // Canonical 48-bit guest physical address limit
    if (gpa >= (1ull << 48)) return false;

    uint64_t *pdpt = getOrCreateChild(root_.va, pml4Index(gpa));
    if (!pdpt) return false;
    uint64_t *pd = getOrCreateChild(pdpt, pdptIndex(gpa));
    if (!pd) return false;
    uint64_t *pt = getOrCreateChild(pd, pdIndex(gpa));
    if (!pt) return false;

    const uint32_t idx = ptIndex(gpa);
    const uint64_t old_pte = pt[idx];
    const uint64_t new_pte = (hv_flags == hvabi::kHvMemNone)
                                 ? (hpa & svm::kNptAddrMask) // Present=0, HPA preserved
                                 : makeLeafPte(hpa, hv_flags);
    pt[idx] = new_pte;
    if (old_pte & svm::kNptPresent) {
        generation_++;
    }
    return true;
}

void NptTable::unmapRange(uint64_t gpa, uint64_t size) {
    if (!root_.va || size == 0) return;
    if ((gpa & 0xfffu) || (size & 0xfffu)) return;

    bool invalidated = false;
    uint64_t cur = gpa;
    const uint64_t end = gpa + size;
    if (end < gpa) return;

    while (cur < end) {
        uint64_t pml4e = root_.va[pml4Index(cur)];
        if (!(pml4e & svm::kNptPresent)) {
            cur = (cur & ~((1ull << 39) - 1)) + (1ull << 39);
            continue;
        }
        uint64_t *pdpt = findTableByPa(pml4e);
        if (!pdpt) break;

        uint64_t pdpte = pdpt[pdptIndex(cur)];
        if (!(pdpte & svm::kNptPresent)) {
            cur = (cur & ~((1ull << 30) - 1)) + (1ull << 30);
            continue;
        }
        uint64_t *pd = findTableByPa(pdpte);
        if (!pd) break;

        uint64_t pde = pd[pdIndex(cur)];
        if (!(pde & svm::kNptPresent)) {
            cur = (cur & ~((1ull << 21) - 1)) + (1ull << 21);
            continue;
        }
        uint64_t *pt = findTableByPa(pde);
        if (!pt) break;

        uint32_t idx = ptIndex(cur);
        if (pt[idx] != 0) {
            if (pt[idx] & svm::kNptPresent) invalidated = true;
            pt[idx] = 0;
        }
        cur += 4096;
    }

    if (invalidated) {
        generation_++;
    }
}

void NptTable::protectRange(uint64_t gpa, uint64_t size, uint64_t hv_flags) {
    if (!root_.va || size == 0) return;
    if ((gpa & 0xfffu) || (size & 0xfffu)) return;

    bool invalidated = false;
    uint64_t cur = gpa;
    const uint64_t end = gpa + size;
    if (end < gpa) return;

    while (cur < end) {
        uint64_t pml4e = root_.va[pml4Index(cur)];
        if (!(pml4e & svm::kNptPresent)) {
            cur = (cur & ~((1ull << 39) - 1)) + (1ull << 39);
            continue;
        }
        uint64_t *pdpt = findTableByPa(pml4e);
        if (!pdpt) break;

        uint64_t pdpte = pdpt[pdptIndex(cur)];
        if (!(pdpte & svm::kNptPresent)) {
            cur = (cur & ~((1ull << 30) - 1)) + (1ull << 30);
            continue;
        }
        uint64_t *pd = findTableByPa(pdpte);
        if (!pd) break;

        uint64_t pde = pd[pdIndex(cur)];
        if (!(pde & svm::kNptPresent)) {
            cur = (cur & ~((1ull << 21) - 1)) + (1ull << 21);
            continue;
        }
        uint64_t *pt = findTableByPa(pde);
        if (!pt) break;

        uint32_t idx = ptIndex(cur);
        uint64_t old_pte = pt[idx];
        if (old_pte != 0) {
            uint64_t new_pte = updateLeafPerms(old_pte, hv_flags);
            if (new_pte != old_pte) {
                pt[idx] = new_pte;
                invalidated = true;
            }
        }
        cur += 4096;
    }

    if (invalidated) {
        generation_++;
    }
}

uint64_t NptTable::lookupPte(uint64_t gpa) const {
    if (!root_.va || gpa >= (1ull << 48)) return 0;

    uint64_t pml4e = root_.va[pml4Index(gpa)];
    if (!(pml4e & svm::kNptPresent)) return 0;
    uint64_t *pdpt = findTableByPa(pml4e);
    if (!pdpt) return 0;

    uint64_t pdpte = pdpt[pdptIndex(gpa)];
    if (!(pdpte & svm::kNptPresent)) return 0;
    uint64_t *pd = findTableByPa(pdpte);
    if (!pd) return 0;

    uint64_t pde = pd[pdIndex(gpa)];
    if (!(pde & svm::kNptPresent)) return 0;
    uint64_t *pt = findTableByPa(pde);
    if (!pt) return 0;

    return pt[ptIndex(gpa)];
}

} // namespace npt
