//
// NptTable.hpp — Pure, host-testable 4-level AMD Nested Page Table (NPT) engine.
//
// All physical page allocation is injected via PageAllocator so the exact same
// page-table code runs in Ring 0 (IOBufferMemoryDescriptor) and in host unit
// tests (malloc + synthetic physical addresses under ASan/UBSan).
//
#ifndef AMDZENHV_NPT_TABLE_HPP
#define AMDZENHV_NPT_TABLE_HPP

#include <stddef.h>
#include <stdint.h>

#include "HvAbi.hpp"
#include "SvmArch.hpp"

namespace npt {

struct PageHandle {
    uint64_t *va;      // Kernel virtual address of zeroed 4KB table page
    uint64_t  pa;      // 4KB-aligned host physical address
    void     *cookie;  // Opaque allocator handle for freePage
};

struct PageAllocator {
    void *ctx;
    bool (*allocPage)(void *ctx, PageHandle &out);
    void (*freePage)(void *ctx, const PageHandle &page);
};

// Tracks every allocated page-table node in a singly-linked list (via a parallel
// small metadata array) so destroy() frees all intermediate tables without needing
// phys->virt reverse lookup in the kernel!
struct TableNode {
    PageHandle page;
    TableNode *next;
};

class NptTable {
public:
    static constexpr uint32_t kMaxTableNodes = 4096; // Supports up to 8 GB of guest RAM in 4KB pages

    NptTable();
    ~NptTable();

    // Initializes root PML4 page. Returns false on allocation failure.
    bool init(const PageAllocator &alloc);
    void destroy();

    bool isValid() const { return root_.va != nullptr; }
    uint64_t rootPa() const { return root_.pa; }
    uint64_t generation() const { return generation_; }
    uint32_t tablePageCount() const { return node_count_; }

    // Maps a single 4KB page: gpa -> hpa with HvMemoryFlags (read/write/exec).
    // Both gpa and hpa must be 4KB aligned.
    bool mapPage(uint64_t gpa, uint64_t hpa, uint64_t hv_flags);

    // Unmaps a 4KB page range [gpa, gpa + size). Bumps generation if any PTE cleared.
    void unmapRange(uint64_t gpa, uint64_t size);

    // Updates permissions on already-mapped pages in [gpa, gpa + size).
    // Bumps generation if permissions were reduced or cleared.
    void protectRange(uint64_t gpa, uint64_t size, uint64_t hv_flags);

    // Looks up the leaf PTE for a 4KB gpa; returns 0 if unmapped.
    uint64_t lookupPte(uint64_t gpa) const;

    // Converts HV_MEMORY_{READ,WRITE,EXEC} to an AMD NPT leaf PTE.
    static uint64_t makeLeafPte(uint64_t hpa, uint64_t hv_flags);

    // Converts HV_MEMORY_* flags to AMD NPT leaf permission bits (preserving address).
    static uint64_t updateLeafPerms(uint64_t old_pte, uint64_t hv_flags);

private:
    uint64_t *findTableByPa(uint64_t pa) const;
    uint64_t *getOrCreateChild(uint64_t *parent_va, uint32_t index);

    PageAllocator alloc_{};
    PageHandle    root_{};
    uint32_t      node_count_ = 0;
    uint64_t      generation_ = 1;

    // Inline small table directory (no heap allocations outside PageAllocator!)
    // Each 4KB PageHandle directory page holds 170 PageHandle entries (24 bytes each).
    static constexpr uint32_t kHandlesPerDirPage = 4096 / sizeof(PageHandle);
    static constexpr uint32_t kMaxDirPages       = 32; // up to 5440 page-table pages (~10.8 GB guest RAM)
    PageHandle dir_pages_[kMaxDirPages]{};
    uint32_t   dir_page_count_ = 0;

    bool recordNode(const PageHandle &h);
};

} // namespace npt

#endif // AMDZENHV_NPT_TABLE_HPP
