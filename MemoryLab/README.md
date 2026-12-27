MemoryLab - CE-style x64 scanner

Features:
- Enumerate local processes and attach to a selected PID.
- First scan: Byte, 4 Bytes, 8 Bytes, Float, Double.
- Next scan: exact, changed, unchanged, increased, decreased.
- Display matching addresses/current values and write a selected result.

Build: Open MemoryLab.vcxproj in Visual Studio 2019/2022 and build x64.
Use only on a process you own or are authorized to debug.

Scope: This milestone is a user-mode scanner using Toolhelp32, VirtualQueryEx, ReadProcessMemory and WriteProcessMemory. It does NOT yet use SvmDriver, execute VMRUN, or implement NPT read/write-view virtualization. It does not claim to make the target see 999 while a separate reader sees 10.
