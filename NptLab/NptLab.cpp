// NptLab.cpp
// Offline, user-mode model of a four-level 4-KiB NPT walk.
// This program does NOT access physical memory, program hardware page tables,
// enable SVM, execute VMRUN, or change any live guest/host mapping.

#include <array>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <unordered_map>

namespace
{
    constexpr std::uint64_t kPageMask = 0x000FFFFFFFFFF000ull;
    constexpr std::uint64_t kPresent  = 1ull << 0;
    constexpr std::uint64_t kWritable = 1ull << 1;
    constexpr std::uint64_t kUser     = 1ull << 2;
    constexpr std::uint64_t kLarge    = 1ull << 7;
    constexpr std::uint64_t kPageSize = 0x1000ull;

    struct PageTable { std::array<std::uint64_t, 512> entries{}; };
    struct Translation
    {
        bool success = false;
        std::uint64_t hpa = 0;
        const char* reason = "not attempted";
    };

    class NptModel
    {
    public:
        void AddTable(std::uint64_t pa) { tables_.try_emplace(pa & kPageMask); }

        void SetEntry(std::uint64_t tablePa, std::uint16_t index, std::uint64_t entry)
        {
            tables_.at(tablePa & kPageMask).entries.at(index) = entry;
        }

        Translation Walk(std::uint64_t rootPa, std::uint64_t gpa, bool write = false) const
        {
            if ((rootPa & (kPageSize - 1)) != 0)
                return { false, 0, "NPT root is not 4-KiB aligned" };

            const std::uint16_t indexes[4] = {
                static_cast<std::uint16_t>((gpa >> 39) & 0x1FF),
                static_cast<std::uint16_t>((gpa >> 30) & 0x1FF),
                static_cast<std::uint16_t>((gpa >> 21) & 0x1FF),
                static_cast<std::uint16_t>((gpa >> 12) & 0x1FF)
            };

            std::uint64_t tablePa = rootPa;
            for (unsigned level = 0; level < 4; ++level)
            {
                const auto table = tables_.find(tablePa & kPageMask);
                if (table == tables_.end())
                    return { false, 0, "page-table page is absent from model" };

                const std::uint64_t entry = table->second.entries[indexes[level]];
                if ((entry & kPresent) == 0)
                    return { false, 0, "entry is not present" };
                if (write && (entry & kWritable) == 0)
                    return { false, 0, "write access denied by NPT entry" };
                if (level < 3 && (entry & kLarge) != 0)
                    return { false, 0, "large-page leaf is outside this 4-KiB model" };

                tablePa = entry & kPageMask;
            }
            return { true, tablePa | (gpa & (kPageSize - 1)), "translated" };
        }

    private:
        std::unordered_map<std::uint64_t, PageTable> tables_;
    };

    constexpr std::uint64_t MakeEntry(std::uint64_t page, bool writable = true)
    {
        return (page & kPageMask) | kPresent | (writable ? kWritable : 0) | kUser;
    }

    void PrintTranslation(const char* label, const Translation& result)
    {
        std::cout << label << ": ";
        if (result.success)
            std::cout << "HPA=0x" << std::hex << result.hpa << std::dec;
        else
            std::cout << "FAULT (" << result.reason << ")";
        std::cout << '\n';
    }

    bool Check(const char* name, bool passed)
    {
        std::cout << (passed ? "[PASS] " : "[FAIL] ") << name << '\n';
        return passed;
    }
}

int main()
{
    constexpr std::uint64_t pml4Pa = 0x1000, pdptPa = 0x2000;
    constexpr std::uint64_t pdPa = 0x3000, ptPa = 0x4000;
    constexpr std::uint64_t pageA = 0xA000, pageB = 0xB000;
    constexpr std::uint64_t gpa = 0x0000000012345000ull;

    const auto i4 = static_cast<std::uint16_t>((gpa >> 39) & 0x1FF);
    const auto i3 = static_cast<std::uint16_t>((gpa >> 30) & 0x1FF);
    const auto i2 = static_cast<std::uint16_t>((gpa >> 21) & 0x1FF);
    const auto i1 = static_cast<std::uint16_t>((gpa >> 12) & 0x1FF);

    NptModel npt;
    npt.AddTable(pml4Pa); npt.AddTable(pdptPa);
    npt.AddTable(pdPa); npt.AddTable(ptPa);
    npt.SetEntry(pml4Pa, i4, MakeEntry(pdptPa));
    npt.SetEntry(pdptPa, i3, MakeEntry(pdPa));
    npt.SetEntry(pdPa, i2, MakeEntry(ptPa));

    std::cout << "AMD NPT four-level translation model (offline only)\n"
              << "GPA: 0x" << std::hex << gpa << std::dec << '\n'
              << "Indexes PML4/PDPT/PD/PT: " << i4 << '/' << i3 << '/' << i2 << '/' << i1
              << "\n\n";

    bool ok = true;

    npt.SetEntry(ptPa, i1, MakeEntry(pageA));
    const auto initial = npt.Walk(pml4Pa, gpa);
    PrintTranslation("Initial mapping", initial);
    ok &= Check("initial GPA resolves to page A", initial.success && initial.hpa == pageA);

    npt.SetEntry(ptPa, i1, MakeEntry(pageB));
    const auto remapped = npt.Walk(pml4Pa, gpa);
    PrintTranslation("Model remap", remapped);
    ok &= Check("same GPA resolves to page B after remap", remapped.success && remapped.hpa == pageB);

    npt.SetEntry(ptPa, i1, MakeEntry(pageB, false));
    const auto readOnlyRead = npt.Walk(pml4Pa, gpa);
    const auto writeDenied = npt.Walk(pml4Pa, gpa, true);
    PrintTranslation("Read-only read", readOnlyRead);
    PrintTranslation("Write-permission test", writeDenied);
    ok &= Check("read-only mapping permits reads", readOnlyRead.success && readOnlyRead.hpa == pageB);
    ok &= Check("read-only mapping rejects writes", !writeDenied.success);

    npt.SetEntry(ptPa, i1, 0);
    const auto unmapped = npt.Walk(pml4Pa, gpa);
    PrintTranslation("After unmap", unmapped);
    ok &= Check("unmapped GPA no longer translates", !unmapped.success);

    npt.SetEntry(ptPa, i1, MakeEntry(pageA));
    const auto recovered = npt.Walk(pml4Pa, gpa);
    PrintTranslation("Remap after unmap", recovered);
    ok &= Check("GPA translates after a fresh mapping", recovered.success && recovered.hpa == pageA);

    const auto badRoot = npt.Walk(pml4Pa + 1, gpa);
    PrintTranslation("Unaligned root test", badRoot);
    ok &= Check("unaligned NPT root is rejected", !badRoot.success);

    if (!ok)
    {
        std::cerr << "\nSELF-TEST FAILED\n";
        return 1;
    }

    std::cout << "\nSELF-TEST PASSED\n"
              << "Mapping, remapping, permission, unmap, and recovery cases passed.\n"
              << "This is a software model, not a live SVM/NPT implementation.\n";
    return 0;
}
