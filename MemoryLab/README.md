MemoryLab - CE-style x64 scanner

Features:
- Enumerate local processes and attach to a selected PID.
- First scan: Byte, 4 Bytes, 8 Bytes, Float, Double.
- Next scan: exact, changed, unchanged, increased, decreased.
- Display matching addresses/current values and write a selected result.

Build: Open MemoryLab.vcxproj in Visual Studio 2019/2022 and build x64.
Use only on a process you own or are authorized to debug.

Scope: The process scanner still uses Toolhelp32, VirtualQueryEx, ReadProcessMemory and WriteProcessMemory. The separate NPT test button uses SvmDriver to run the isolated Guest test; it does not yet virtualize arbitrary target-process memory or make a selected process see a shadow value.


NPT driver integration:
- The "執行 NPT 測試" button connects to `\\\\.\\SvmDriver` and uses the shared SVM IOCTL interface.
- It allocates VMCB/NPT resources when needed, requests the existing hardware Guest NPT test, reads the returned result fields, and releases resources only when this button allocated them.
- A PASS means the isolated Guest test read 999 through NPT, wrote 777 to the shadow backing page, and left the original page at 100.
- The process scanner still uses Win32 process-memory APIs. Arbitrary target-process memory virtualization is a separate next milestone; this button does not claim that target processes are already running under the Guest/NPT.
