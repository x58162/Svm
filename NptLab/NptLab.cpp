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

    struct PageTable
    {
        std::array<std::uint64_t, 512> entries{};
    };

    struct Translation
    {
        bool success = false;
        std::uint64_t hpa = 0;
        const char* reason = "not attempted";
    };

    class NptModel
    {
    public:
        void AddTable(std::uint64_t physicalAddress)
        {
            tables_.try_emplace(physicalAddress & kPageMask);
        }

        void SetEntry(
            std::uint64_t tablePa,
            std::uint16_t index,
            std::uint64_t entry)
        {
            tables_.at(tablePa & kPageMask).entries.at(index) = entry;
        }

        Translation Walk(std::uint64_t nptRootPa, std::uint64_t gpa,
                         bool writeAccess = false) const
        {
            if ((nptRootPa & (kPageSize - 1)) != 0)
                return { false, 0, "NPT root is not 4-KiB aligned" };

            const std::uint16_t index[4] = {
                static_cast<std::uint16_t>((gpa >> 39) & 0x1FF),
                static_cast<std::uint16_t>((gpa >> 30) & 0x1FF),
                static_cast<std::uint16_t>((gpa >> 21) & 0x1FF),
                static_cast<std::uint16_t>((gpa >> 12) & 0x1FF)
            };

            std::uint64_t tablePa = nptRootPa;
            for (unsigned level = 0; level < 4; ++level)
            {
                const auto table = tables_.find(tablePa & kPageMask);
                if (table == tables_.end())
                    return { false, 0, "page-table page is absent from model" };

                const std::uint64_t entry = table->second.entries[index[level]];
                if ((entry & kPresent) == 0)
                    return { false, 0, "entry is not present" };

                if (writeAccess && (entry & kWritable) == 0)
                    return { false, 0, "write access denied by NPT entry" };

                // This teaching model intentionally handles only 4-KiB leaves.
                if (level < 3 && (entry & kLarge) != 0)
                    return { false, 0, "large-page leaf is outside this 4-KiB model" };

                tablePa = entry & kPageMask;
            }

            return { true, tablePa | (gpa & (kPageSize - 1)), "translated" };
        }

    private:
        std::unordered_map<std::uint64_t, PageTable> tables_;
    };

    constexpr std::uint64_t MakeEntry(std::uint64_t nextPage, bool writable = true)
    {
        return (nextPage & kPageMask) | kPresent | (writable ? kWritable : 0) | kUser;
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
}

int main()
{
    // Synthetic physical addresses for page-table pages and two data pages.
    constexpr std::uint64_t pml4Pa = 0x1000;
    constexpr std::uint64_t pdptPa = 0x2000;
    constexpr std::uint64_t pdPa   = 0x3000;
    constexpr std::uint64_t ptPa   = 0x4000;
    constexpr std::uint64_t pageA  = 0xA000;
    constexpr std::uint64_t pageB  = 0xB000;
    constexpr std::uint64_t gpa    = 0x0000000012345000ull;

    const auto pml4Index = static_cast<std::uint16_t>((gpa >> 39) & 0x1FF);
    const auto pdptIndex = static_cast<std::uint16_t>((gpa >> 30) & 0x1FF);
    const auto pdIndex   = static_cast<std::uint16_t>((gpa >> 21) & 0x1FF);
    const auto ptIndex   = static_cast<std::uint16_t>((gpa >> 12) & 0x1FF);

    NptModel npt;
    npt.AddTable(pml4Pa);
    npt.AddTable(pdptPa);
    npt.AddTable(pdPa);
    npt.AddTable(ptPa);

    npt.SetEntry(pml4Pa, pml4Index, MakeEntry(pdptPa));
    npt.SetEntry(pdptPa, pdptIndex, MakeEntry(pdPa));
    npt.SetEntry(pdPa, pdIndex, MakeEntry(ptPa));

    std::cout << "AMD NPT four-level translation model (offline only)\n";
    std::cout << "GPA: 0x" << std::hex << gpa << std::dec << '\n';
    std::cout << "Indexes PML4/PDPT/PD/PT: "
              << pml4Index << '/' << pdptIndex << '/'
              << pdIndex << '/' << ptIndex << "\n\n";

    // First mapping: the selected GPA resolves to synthetic page A.
    npt.SetEntry(ptPa, ptIndex, MakeEntry(pageA));
    const Translation first = npt.Walk(pml4Pa, gpa);
    PrintTranslation("Initial mapping", first);

    // Change only the model's leaf entry: the same GPA now resolves to page B.
    // No real memory page is copied or modified by this program.
    npt.SetEntry(ptPa, ptIndex, MakeEntry(pageB));
    const Translation second = npt.Walk(pml4Pa, gpa);
    PrintTranslation("Model remap", second);

    const Translation writeDenied = [&]() {
        npt.SetEntry(ptPa, ptIndex, MakeEntry(pageB, false));
        return npt.Walk(pml4Pa, gpa, true);
    }();
    PrintTranslation("Write-permission test", writeDenied);

    if (!first.success || !second.success ||
        first.hpa != pageA || second.hpa != pageB ||
        writeDenied.success)
    {
        std::cerr << "SELF-TEST FAILED\n";
        return 1;
    }

    std::cout << "\nSELF-TEST PASSED\n"
              << "The same GPA resolved to two different synthetic HPAs.\n"
              << "This is a software model, not a live SVM/NPT implementation.\n";
    return 0;
}
