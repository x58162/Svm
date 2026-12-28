#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <Shellapi.h>
#include <cstdlib>
#include <cwchar>
#include <string>
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
 int argc=0; LPWSTR* argv=CommandLineToArgvW(GetCommandLineW(),&argc);
 if(!argv||argc!=3){if(argv)LocalFree(argv);return 2;}
 wchar_t* end=nullptr; unsigned long pid=wcstoul(argv[1],&end,10); bool valid=(end!=argv[1]&&end&&*end==0); std::wstring dll=argv[2]; LocalFree(argv);
 if(!pid||!valid||dll.empty())return 3;
 HANDLE p=OpenProcess(PROCESS_CREATE_THREAD|PROCESS_QUERY_INFORMATION|PROCESS_VM_OPERATION|PROCESS_VM_WRITE,FALSE,pid); if(!p)return 10;
 // This helper is intentionally x86-only: refuse to inject into a native x64 target.
 BOOL targetWow64=FALSE;
 if(!IsWow64Process(p,&targetWow64)||!targetWow64){CloseHandle(p);return 14;}
 SIZE_T n=(dll.size()+1)*sizeof(wchar_t); void* remote=VirtualAllocEx(p,nullptr,n,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE); if(!remote){CloseHandle(p);return 11;}
 BOOL wrote=WriteProcessMemory(p,remote,dll.c_str(),n,nullptr); HMODULE k=GetModuleHandleW(L"kernel32.dll");
 auto load=reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(k,"LoadLibraryW"));
 HANDLE t=wrote&&load?CreateRemoteThread(p,nullptr,0,load,remote,0,nullptr):nullptr; DWORD result=12;
 if(t){DWORD wait=WaitForSingleObject(t,15000),code=0;result=(wait==WAIT_OBJECT_0&&GetExitCodeThread(t,&code)&&code)?0:13;CloseHandle(t);}
 VirtualFreeEx(p,remote,0,MEM_RELEASE);CloseHandle(p);return (int)result;
}