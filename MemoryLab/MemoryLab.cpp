#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include "..\\include\\SvmShared.h"
#include "MemoryLabCapture.h"
#include <TlHelp32.h>
#include <CommCtrl.h>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <climits>
#include <cerrno>
#include <utility>
#include <new>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <sstream>
#include <iomanip>
#pragma comment(lib, "Comctl32.lib")

enum { C_PROCESS=1001,C_REFRESH,C_ATTACH,C_TYPE,C_VALUE,C_FIRST,C_FILTER,C_NEXT,C_WRITEVAL,C_WRITE,C_NPTTEST,C_NPTVALUE,C_LIST,C_STATUS,C_NPTMAP,C_ADDRESS,C_ADDRSEARCH,C_NPTUNMAP,C_MONITOR,C_NPTSTART,C_NPTSTOP,C_NPTRUN,C_THREADS,C_TIDSELECT,C_SHADOWWRITE };
enum class Kind { U8,I32,I64,F32,F64 };
enum class Mode { Exact,Changed,Same,Increased,Decreased };
struct Hit { uintptr_t address; std::vector<unsigned char> old; };
HWND hProc,hType,hValue,hFilter,hWrite,hList,hStatus,hAddress,hMonitorCheck,hThreadSelect=nullptr;
HWND hMonitorWindow=nullptr,hMonitorList=nullptr,hMonitorDetail=nullptr,hMonitorApiFilter=nullptr,hMonitorMin=nullptr,hMonitorMax=nullptr,hMonitorHex=nullptr,hMonitorAscii=nullptr,hMonitorClear=nullptr,hMonitorToggle=nullptr;
HANDLE hCaptureMapping=nullptr; MLCAP_SHARED* gCapture=nullptr; LONG gMonitorRead=0; std::vector<MLCAP_EVENT> gMonitorEvents;
HANDLE hTarget=nullptr; DWORD targetPid=0; Kind kind=Kind::I32;
std::vector<Hit> hits; bool baseline=false; bool nptWorkloadRunning=false; bool nptMapOwned=false; bool nptRangeMapped=false; DWORD nptMappedPid=0; uintptr_t nptMappedAddress=0; ULONG nptMappedOriginalValue=0;
constexpr size_t MAX_HITS=100000, CHUNK=1<<20;

void CloseCapture();

void Status(const std::wstring&s){SetWindowTextW(hStatus,s.c_str());}
size_t ValueSize(){switch(kind){case Kind::U8:return 1;case Kind::I32:return 4;case Kind::I64:return 8;case Kind::F32:return 4;case Kind::F64:return 8;}return 4;}
bool Parse(const wchar_t*s,std::vector<unsigned char>&b){
 b.assign(ValueSize(),0);wchar_t*e=nullptr;
 switch(kind){
 case Kind::U8:{auto v=wcstoul(s,&e,0);if(e==s||*e||v>255)return false;uint8_t x=(uint8_t)v;memcpy(b.data(),&x,1);return true;}
 case Kind::I32:{auto v=wcstoll(s,&e,0);if(e==s||*e||v<INT32_MIN||v>INT32_MAX)return false;int32_t x=(int32_t)v;memcpy(b.data(),&x,4);return true;}
 case Kind::I64:{int64_t x=wcstoll(s,&e,0);if(e==s||*e)return false;memcpy(b.data(),&x,8);return true;}
 case Kind::F32:{float x=wcstof(s,&e);if(e==s||*e)return false;memcpy(b.data(),&x,4);return true;}
 case Kind::F64:{double x=wcstod(s,&e);if(e==s||*e)return false;memcpy(b.data(),&x,8);return true;}
 }return false;
}
std::wstring Display(const unsigned char*p){
 std::wostringstream o;
 switch(kind){
 case Kind::U8:{uint8_t x;memcpy(&x,p,1);o<<(unsigned)x;break;}
 case Kind::I32:{int32_t x;memcpy(&x,p,4);o<<x;break;}
 case Kind::I64:{int64_t x;memcpy(&x,p,8);o<<x;break;}
 case Kind::F32:{float x;memcpy(&x,p,4);o<<std::setprecision(7)<<x;break;}
 case Kind::F64:{double x;memcpy(&x,p,8);o<<std::setprecision(15)<<x;break;}
 }return o.str();
}
long double Number(const unsigned char*p){
 switch(kind){
 case Kind::U8:{uint8_t x;memcpy(&x,p,1);return x;}
 case Kind::I32:{int32_t x;memcpy(&x,p,4);return x;}
 case Kind::I64:{int64_t x;memcpy(&x,p,8);return (long double)x;}
 case Kind::F32:{float x;memcpy(&x,p,4);return x;}
 case Kind::F64:{double x;memcpy(&x,p,8);return x;}
 }return 0;
}
bool ReleaseNptResources(){
 if(!nptRangeMapped&&!nptMapOwned)return true;
 HANDLE d=CreateFileW(SVM_USER_DEVICE_PATH,GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
 if(d==INVALID_HANDLE_VALUE){Status(L"無法連接 Driver；保留 NPT 資源狀態。");return false;}
 DWORD bytes=0;SVM_STATUS result{};
 if(nptRangeMapped){
  SVM_PROCESS_RANGE_REQUEST request{};request.ProcessId=nptMappedPid;request.Address=(ULONG64)nptMappedAddress;request.Length=1;
  if(!DeviceIoControl(d,IOCTL_SVM_UNMAP_PROCESS_RANGE,&request,sizeof(request),&result,sizeof(result),&bytes,nullptr)){
   DWORD error=GetLastError();CloseHandle(d);Status(L"NPT 解除映射失敗，Win32="+std::to_wstring(error)+L"；保留資源狀態。");return false;
  }
  nptRangeMapped=false;nptMappedPid=0;nptMappedAddress=0;nptMappedOriginalValue=0;
 }
 if(nptMapOwned){
  if(!DeviceIoControl(d,IOCTL_SVM_FREE_VMCB,nullptr,0,&result,sizeof(result),&bytes,nullptr)){
   DWORD error=GetLastError();CloseHandle(d);Status(L"Driver 資源釋放失敗，Win32="+std::to_wstring(error)+L"；保留所有權狀態。");return false;
  }
  nptMapOwned=false;
 }
 CloseHandle(d);return true;
}
bool ClearTarget(){
 if(!ReleaseNptResources())return false;
 if(hTarget)CloseHandle(hTarget);hTarget=nullptr;targetPid=0;hits.clear();baseline=false;ListView_DeleteAllItems(hList);return true;
}
void Refresh(){
 SendMessageW(hProc,CB_RESETCONTENT,0,0);HANDLE s=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
 if(s==INVALID_HANDLE_VALUE){Status(L"無法列舉程序");return;}
 PROCESSENTRY32W p{};p.dwSize=sizeof(p);
 if(Process32FirstW(s,&p))do{
  std::wstring t=p.szExeFile+std::wstring(L"  [PID ")+std::to_wstring(p.th32ProcessID)+L"]";
  int i=(int)SendMessageW(hProc,CB_ADDSTRING,0,(LPARAM)t.c_str());SendMessageW(hProc,CB_SETITEMDATA,i,p.th32ProcessID);
 }while(Process32NextW(s,&p));
 CloseHandle(s);if(SendMessageW(hProc,CB_GETCOUNT,0,0)>0)SendMessageW(hProc,CB_SETCURSEL,0,0);
 Status(L"選擇你自己的測試程序，再按「附加」");
}
void PopulateTargetThreadSelect(){
 if(!hThreadSelect)return;
 SendMessageW(hThreadSelect,CB_RESETCONTENT,0,0);
 if(!targetPid)return;
 HANDLE snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
 if(snapshot==INVALID_HANDLE_VALUE)return;
 THREADENTRY32 entry{};entry.dwSize=sizeof(entry);
 if(Thread32First(snapshot,&entry))do{
  if(entry.th32OwnerProcessID==targetPid){
   HANDLE thread=OpenThread(THREAD_QUERY_LIMITED_INFORMATION,FALSE,entry.th32ThreadID);
   if(thread){
    DWORD exitCode=0;bool running=GetExitCodeThread(thread,&exitCode)&&exitCode==STILL_ACTIVE;
    CloseHandle(thread);
    if(running){
     std::wstring label=L"TID "+std::to_wstring(entry.th32ThreadID)+L" [RUNNING] Priority "+std::to_wstring(entry.tpBasePri);
     int index=(int)SendMessageW(hThreadSelect,CB_ADDSTRING,0,(LPARAM)label.c_str());
     if(index>=0)SendMessageW(hThreadSelect,CB_SETITEMDATA,index,entry.th32ThreadID);
    }
   }
  }
  entry.dwSize=sizeof(entry);
 }while(Thread32Next(snapshot,&entry));
 CloseHandle(snapshot);
 if(SendMessageW(hThreadSelect,CB_GETCOUNT,0,0)>0)SendMessageW(hThreadSelect,CB_SETCURSEL,0,0);
}
DWORD GetSelectedTargetTid(){
 int index=(int)SendMessageW(hThreadSelect,CB_GETCURSEL,0,0);
 return index>=0?(DWORD)SendMessageW(hThreadSelect,CB_GETITEMDATA,index,0):0;
}
void ListTargetThreads(){
 if(!targetPid){Status(L"請先附加目標程序");return;}
 PopulateTargetThreadSelect();
 HANDLE snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
 if(snapshot==INVALID_HANDLE_VALUE){Status(L"建立執行緒快照失敗，Win32="+std::to_wstring(GetLastError()));return;}
 THREADENTRY32 entry{};entry.dwSize=sizeof(entry);
 std::wostringstream out;out<<L"PID "<<targetPid<<L" 唯讀執行緒檢查：";
 DWORD count=0,opened=0,alive=0;bool more=Thread32First(snapshot,&entry)!=FALSE;
 while(more){
  if(entry.th32OwnerProcessID==targetPid){
   ++count;
   if(count<=24){
    out<<L"\r\nTID="<<entry.th32ThreadID<<L" BasePriority="<<entry.tpBasePri;
    HANDLE thread=OpenThread(THREAD_QUERY_LIMITED_INFORMATION,FALSE,entry.th32ThreadID);
    if(!thread){out<<L" OpenThreadError="<<GetLastError();}
    else{
     ++opened;DWORD exitCode=0;
     if(GetExitCodeThread(thread,&exitCode)){
      if(exitCode==STILL_ACTIVE){++alive;out<<L" State=RUNNING";}
      else out<<L" State=EXITED ExitCode="<<exitCode;
     }else out<<L" ExitQueryError="<<GetLastError();
     FILETIME created{},exited{},kernel{},user{};
     if(GetThreadTimes(thread,&created,&exited,&kernel,&user)){
      ULARGE_INTEGER k{},u{};k.LowPart=kernel.dwLowDateTime;k.HighPart=kernel.dwHighDateTime;
      u.LowPart=user.dwLowDateTime;u.HighPart=user.dwHighDateTime;
      out<<L" Kernel100ns="<<k.QuadPart<<L" User100ns="<<u.QuadPart;
     }else out<<L" TimesError="<<GetLastError();
     GROUP_AFFINITY affinity{};
     if(GetThreadGroupAffinity(thread,&affinity)){
      out<<L" Group="<<affinity.Group<<L" AffinityMask=0x"<<std::hex<<affinity.Mask<<std::dec;
     }else out<<L" AffinityError="<<GetLastError();
     PROCESSOR_NUMBER ideal{};
     if(GetThreadIdealProcessorEx(thread,&ideal)){
      out<<L" IdealCPU=G"<<ideal.Group<<L":N"<<(unsigned)ideal.Number;
     }else out<<L" IdealCPU=Unavailable("<<GetLastError()<<L")";
     CloseHandle(thread);
    }
   }
  }
  entry.dwSize=sizeof(entry);more=Thread32Next(snapshot,&entry)!=FALSE;
 }
 CloseHandle(snapshot);
 if(count==0)out<<L"\r\n（沒有列舉到執行緒；程序可能已結束）";
 else if(count>24)out<<L"\r\n…另有 "<<(count-24)<<L" 條未展開";
 out<<L"\r\n總數="<<count<<L" Opened="<<opened<<L" Running="<<alive;
 out<<L"\r\n僅查詢存活狀態、CPU 群組/允許遮罩與理想 CPU；未暫停、未修改執行緒。";
 Status(out.str());
}
void Attach(){
 int i=(int)SendMessageW(hProc,CB_GETCURSEL,0,0);if(i<0){Status(L"先選程序");return;}
 DWORD pid=(DWORD)SendMessageW(hProc,CB_GETITEMDATA,i,0);
 HANDLE h=OpenProcess(PROCESS_QUERY_INFORMATION|PROCESS_VM_READ|PROCESS_VM_WRITE|PROCESS_VM_OPERATION,FALSE,pid);
 if(!h){Status(L"附加失敗，Win32="+std::to_wstring(GetLastError()));return;}
 if(!ClearTarget()){CloseHandle(h);return;}CloseCapture();if(hMonitorCheck)SendMessageW(hMonitorCheck,BM_SETCHECK,BST_UNCHECKED,0);hTarget=h;targetPid=pid;PopulateTargetThreadSelect();Status(L"已附加 PID "+std::to_wstring(pid)+L"；按「更新 TID」載入可選清單。");
}
bool Read(uintptr_t a,unsigned char*p,size_t n){SIZE_T z=0;return ReadProcessMemory(hTarget,(LPCVOID)a,p,n,&z)&&z==n;}
void ShowHits(){
 ListView_DeleteAllItems(hList);
 for(size_t i=0;i<hits.size();++i){
  wchar_t a[40];swprintf_s(a,L"0x%016llX",(unsigned long long)hits[i].address);
  LVITEMW it{};it.mask=LVIF_TEXT;it.iItem=(int)i;it.pszText=a;int row=ListView_InsertItem(hList,&it);
  auto v=Display(hits[i].old.data());ListView_SetItemText(hList,row,1,(LPWSTR)v.c_str());
 }
}
bool ParseAddress(const wchar_t* text,uintptr_t& address){
 if(!text||!*text)return false;
 wchar_t* end=nullptr;errno=0;
 unsigned long long value=wcstoull(text,&end,0);
 if(end==text||*end||errno==ERANGE||value>(unsigned long long)(uintptr_t)-1)return false;
 address=(uintptr_t)value;return address!=0;
}
void SearchAddress(){
 if(!hTarget){Status(L"請先附加程序");return;}
 wchar_t text[128]{};GetWindowTextW(hAddress,text,128);uintptr_t address=0;
 if(!ParseAddress(text,address)){Status(L"地址格式錯誤；可輸入 0x 開頭的十六進位地址");return;}
 kind=(Kind)SendMessageW(hType,CB_GETCURSEL,0,0);
 std::vector<unsigned char> value(ValueSize());
 if(!Read(address,value.data(),value.size())){Status(L"讀取地址失敗，Win32="+std::to_wstring(GetLastError()));return;}
 auto it=std::find_if(hits.begin(),hits.end(),[&](const Hit& h){return h.address==address;});
 if(it==hits.end()){Hit h{};h.address=address;h.old=value;hits.push_back(std::move(h));}
 else it->old=value;
 std::sort(hits.begin(),hits.end(),[](const Hit& a,const Hit& b){return a.address<b.address;});
 baseline=true;ShowHits();
 auto found=std::find_if(hits.begin(),hits.end(),[&](const Hit& h){return h.address==address;});
 if(found!=hits.end()){int row=(int)std::distance(hits.begin(),found);ListView_SetItemState(hList,row,LVIS_SELECTED|LVIS_FOCUSED,LVIS_SELECTED|LVIS_FOCUSED);ListView_EnsureVisible(hList,row,FALSE);}
 Status(L"地址查詢成功：0x"+[&](){std::wostringstream o;o<<std::hex<<(unsigned long long)address;return o.str();}()+L" = "+Display(value.data()));
}
void FirstScan(){
 if(!hTarget){Status(L"請先附加程序");return;}
 kind=(Kind)SendMessageW(hType,CB_GETCURSEL,0,0);
 wchar_t t[128]{};GetWindowTextW(hValue,t,128);std::vector<unsigned char>want;if(!Parse(t,want)){Status(L"搜尋值格式錯誤");return;}
 hits.clear();SYSTEM_INFO si{};GetSystemInfo(&si);uintptr_t cur=(uintptr_t)si.lpMinimumApplicationAddress,max=(uintptr_t)si.lpMaximumApplicationAddress;size_t n=ValueSize();
 std::vector<unsigned char>b(CHUNK);
 while(cur<max&&hits.size()<MAX_HITS){
  MEMORY_BASIC_INFORMATION m{};if(!VirtualQueryEx(hTarget,(LPCVOID)cur,&m,sizeof(m)))break;
  uintptr_t base=(uintptr_t)m.BaseAddress,end=base+m.RegionSize;if(end<=cur)break;
  DWORD p=m.Protect&0xff;bool ok=p==PAGE_READONLY||p==PAGE_READWRITE||p==PAGE_WRITECOPY||p==PAGE_EXECUTE_READ||p==PAGE_EXECUTE_READWRITE||p==PAGE_EXECUTE_WRITECOPY;
  if(m.State==MEM_COMMIT&&ok&&!(m.Protect&(PAGE_GUARD|PAGE_NOACCESS))){
   // Keep an n-1 byte overlap so values spanning adjacent read chunks are not missed.
   // Advancing by ask-(n-1) avoids duplicate candidate addresses in the next chunk.
   for(uintptr_t a=base;a<end&&hits.size()<MAX_HITS;){
    SIZE_T ask=(SIZE_T)(std::min)(uintptr_t(CHUNK),end-a),got=0;
    if(!ReadProcessMemory(hTarget,(LPCVOID)a,b.data(),ask,&got)||got<n)break;
    for(SIZE_T k=0;k+n<=got&&hits.size()<MAX_HITS;++k)
     if(!memcmp(b.data()+k,want.data(),n)){Hit h{};h.address=a+k;h.old.assign(b.begin()+k,b.begin()+k+n);hits.push_back(std::move(h));}
    if(ask<=n-1)break;
    a+=ask-(n-1);
   }
  }cur=end;
 }
 baseline=true;ShowHits();Status(L"首次掃描完成，命中 "+std::to_wstring(hits.size())+L" 筆（最多保留 100000 筆）");
}
void NextScan(){
 if(!hTarget||!baseline){Status(L"先做首次掃描");return;}
 kind=(Kind)SendMessageW(hType,CB_GETCURSEL,0,0);Mode mode=(Mode)SendMessageW(hFilter,CB_GETCURSEL,0,0);
 wchar_t t[128]{};GetWindowTextW(hValue,t,128);std::vector<unsigned char>want;
 if(mode==Mode::Exact&&!Parse(t,want)){Status(L"搜尋值格式錯誤");return;}
 size_t n=ValueSize();std::vector<Hit> keep;keep.reserve(hits.size());
 for(auto&h:hits){std::vector<unsigned char>now(n);if(!Read(h.address,now.data(),n))continue;bool match=false;
  if(mode==Mode::Exact)match=!memcmp(now.data(),want.data(),n);
  else {auto a=Number(now.data()),b=Number(h.old.data());switch(mode){case Mode::Changed:match=a!=b;break;case Mode::Same:match=a==b;break;case Mode::Increased:match=a>b;break;case Mode::Decreased:match=a<b;break;default:break;}}
  if(match){h.old=std::move(now);keep.push_back(std::move(h));}
 }
 hits.swap(keep);ShowHits();Status(L"再次掃描完成，剩餘 "+std::to_wstring(hits.size())+L" 筆");
}
void RunNptTest(){
 HANDLE d=CreateFileW(SVM_USER_DEVICE_PATH,GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
 if(d==INVALID_HANDLE_VALUE){Status(L"無法連接 SvmDriver，Win32="+std::to_wstring(GetLastError()));return;}
 DWORD bytes=0;SVM_STATUS state{};
 if(!DeviceIoControl(d,IOCTL_SVM_GET_STATUS,nullptr,0,&state,sizeof(state),&bytes,nullptr)){
  Status(L"讀取 Driver 狀態失敗，Win32="+std::to_wstring(GetLastError()));CloseHandle(d);return;
 }
 bool ownAllocation=false;
 if((state.Flags&SVM_FLAG_VMCB_ALLOCATED)==0){
  if(!DeviceIoControl(d,IOCTL_SVM_ALLOCATE_VMCB,nullptr,0,&state,sizeof(state),&bytes,nullptr)){
   Status(L"配置 VMCB/NPT 失敗，Win32="+std::to_wstring(GetLastError()));CloseHandle(d);return;
  }
  ownAllocation=true;
 }
 SVM_STATUS result{};
 BOOL ok=DeviceIoControl(d,IOCTL_SVM_RUN_VMRUN,nullptr,0,&result,sizeof(result),&bytes,nullptr);
 DWORD runError=ok?ERROR_SUCCESS:GetLastError();
 if(ok){
  if(result.NptEnabled&&result.NptTestPassed&&result.GuestReadValue==25&&result.ShadowWriteValue==100&&result.OriginalValue==25){
   Status(L"獨立 Guest NPT PASS：Guest 讀取 25、Shadow 寫入 100、Original 保持 25；此結果驗證的是合成 Fixture。");
  }else{
   Status(L"VMRUN 已返回，但 NPT 結果未通過或此 Driver 不是 NPT 模式。");
  }
 }else{
  Status(L"NPT VMRUN 失敗，Win32="+std::to_wstring(runError));
 }
 if(ownAllocation){
  SVM_STATUS ignored{};
  DeviceIoControl(d,IOCTL_SVM_FREE_VMCB,nullptr,0,&ignored,sizeof(ignored),&bytes,nullptr);
 }
 CloseHandle(d);
}
void RunNptProcessValueTest(){
 if(!hTarget||targetPid==0){Status(L"先附加自己的測試程序");return;}
 int row=ListView_GetNextItem(hList,-1,LVNI_SELECTED);
 if(row<0||(size_t)row>=hits.size()){Status(L"先選取一筆 4-byte 掃描結果");return;}
 if(hits[row].old.size()!=sizeof(ULONG)){Status(L"NPT 目標測試目前只支援 4 Bytes 整數");return;}
 wchar_t text[128]{};GetWindowTextW(hWrite,text,128);wchar_t* end=nullptr;
 unsigned long replacement=wcstoul(text,&end,0);
 if(end==text||*end||replacement>0xFFFFFFFFUL){Status(L"替換值格式錯誤");return;}
 // Refresh the selected address immediately before submitting the NPT request.
 // The scan result's cached value may be stale while the target process keeps running.
 ULONG expected=0;
 unsigned char currentValue[sizeof(ULONG)]{};
 if(!Read(hits[row].address,currentValue,sizeof(currentValue))){
  Status(L"讀取選取地址的即時值失敗，Win32="+std::to_wstring(GetLastError()));
  return;
 }
 memcpy(&expected,currentValue,sizeof(expected));
 hits[row].old.assign(currentValue,currentValue+sizeof(currentValue));
 ShowHits();
 ListView_SetItemState(hList,row,LVIS_SELECTED,LVIS_SELECTED);
 SVM_PROCESS_VALUE_REQUEST request{};request.ProcessId=targetPid;request.Address=(ULONG64)hits[row].address;
 request.ExpectedValue=expected;request.ReplacementValue=(ULONG)replacement;
 HANDLE d=CreateFileW(SVM_USER_DEVICE_PATH,GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
 if(d==INVALID_HANDLE_VALUE){Status(L"無法連接 SvmDriver，Win32="+std::to_wstring(GetLastError()));return;}
 DWORD bytes=0;SVM_STATUS state{};
 if(!DeviceIoControl(d,IOCTL_SVM_GET_STATUS,nullptr,0,&state,sizeof(state),&bytes,nullptr)){
  Status(L"讀取 Driver 狀態失敗，Win32="+std::to_wstring(GetLastError()));CloseHandle(d);return;
 }
 bool ownAllocation=false;
 if((state.Flags&SVM_FLAG_VMCB_ALLOCATED)==0){
  if(!DeviceIoControl(d,IOCTL_SVM_ALLOCATE_VMCB,nullptr,0,&state,sizeof(state),&bytes,nullptr)){
   Status(L"配置 VMCB/NPT 失敗，Win32="+std::to_wstring(GetLastError()));CloseHandle(d);return;
  }
  ownAllocation=true;
 }
 SVM_STATUS result{};
 BOOL ok=DeviceIoControl(d,IOCTL_SVM_RUN_PROCESS_VALUE,&request,sizeof(request),&result,sizeof(result),&bytes,nullptr);
 DWORD error=ok?ERROR_SUCCESS:GetLastError();
 if(ok&&result.NptTestPassed&&result.GuestReadValue==(ULONG)replacement&&result.ShadowWriteValue==(ULONG)replacement&&result.OriginalValue==expected){
  std::wostringstream message;message<<L"隔離 Guest 雙視圖 PASS：目標 PID "<<targetPid<<L" 的頁面已作為測試輸入；Guest Read="<<result.GuestReadValue<<L"；Guest Shadow="<<result.ShadowWriteValue<<L"；Host Original="<<result.OriginalValue<<L"。注意：目標程序本身未在 Guest 執行，遊戲讀取仍是原始視圖。";Status(message.str());
 }else{
  std::wostringstream message;message<<L"隔離 Guest 雙視圖測試失敗：Win32="<<error<<L" Passed="<<result.NptTestPassed<<L" GuestOriginal="<<result.GuestReadValue<<L" GuestShadow="<<result.ShadowWriteValue<<L" HostOriginal="<<result.OriginalValue<<L" Expected="<<expected<<L" Replacement="<<replacement;Status(message.str());
 }
 if(ownAllocation){SVM_STATUS ignored{};DeviceIoControl(d,IOCTL_SVM_FREE_VMCB,nullptr,0,&ignored,sizeof(ignored),&bytes,nullptr);}
 CloseHandle(d);
}
bool WriteSelectedShadowValue(){
 if(!hTarget||targetPid==0){Status(L"先附加目標程序");return false;}
 int row=ListView_GetNextItem(hList,-1,LVNI_SELECTED);
 if(row<0||(size_t)row>=hits.size()){Status(L"先選取已映射的地址結果");return false;}
 if(!nptRangeMapped||nptMappedPid!=targetPid||nptMappedAddress!=hits[row].address){
  Status(L"請先選取目前已映射的同一地址，再執行「寫入 Shadow」。");return false;
 }
 wchar_t text[128]{};GetWindowTextW(hWrite,text,128);wchar_t* end=nullptr;
 unsigned long replacement=wcstoul(text,&end,0);
 if(end==text||*end||replacement>0xFFFFFFFFUL){Status(L"Shadow 替換值格式錯誤");return false;}
 SVM_SHADOW_WRITE_REQUEST request{};
 request.ProcessId=targetPid;
 request.ExpectedOriginalValue=nptMappedOriginalValue;
 request.Address=(ULONG64)hits[row].address;
 request.ReplacementValue=(ULONG)replacement;
 HANDLE d=CreateFileW(SVM_USER_DEVICE_PATH,GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
 if(d==INVALID_HANDLE_VALUE){Status(L"無法連接 SvmDriver，Win32="+std::to_wstring(GetLastError()));return false;}
 DWORD bytes=0;SVM_STATUS result{};
 BOOL ok=DeviceIoControl(d,IOCTL_SVM_WRITE_SHADOW_VALUE,&request,sizeof(request),&result,sizeof(result),&bytes,nullptr);
 DWORD error=ok?ERROR_SUCCESS:GetLastError();
 CloseHandle(d);
 if(ok&&result.NptTestPassed&&result.ShadowWriteValue==(ULONG)replacement&&result.OriginalValue==nptMappedOriginalValue){
  std::wostringstream message;
  message<<L"Shadow 寫入 PASS：PID "<<targetPid<<L"；GVA=0x"<<std::hex<<(unsigned long long)hits[row].address
   <<L"；Host Original="<<std::dec<<result.OriginalValue
   <<L"；Guest Shadow="<<result.ShadowWriteValue
   <<L"。只修改私有 Shadow 頁，Original 未回寫。";
  Status(message.str());
 }else{
  std::wostringstream message;
  message<<L"Shadow 寫入未通過：Win32="<<error<<L"；Original="<<result.OriginalValue
   <<L"；Shadow="<<result.ShadowWriteValue<<L"；ExpectedOriginal="<<nptMappedOriginalValue
   <<L"；Replacement="<<replacement<<L"。";
  Status(message.str());
  return true;
 }
 return false;
}
void UnmapSelectedPageFromNpt(){
 if(!hTarget||targetPid==0){Status(L"先附加目標程序");return;}
 int row=ListView_GetNextItem(hList,-1,LVNI_SELECTED);
 if(row<0||(size_t)row>=hits.size()){Status(L"先選取已映射的地址結果");return;}
 SVM_PROCESS_RANGE_REQUEST request{};request.ProcessId=targetPid;
 request.Address=(ULONG64)hits[row].address;request.Length=1;
 HANDLE d=CreateFileW(SVM_USER_DEVICE_PATH,GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
 if(d==INVALID_HANDLE_VALUE){Status(L"無法連接 SvmDriver，Win32="+std::to_wstring(GetLastError()));return;}
 DWORD bytes=0;SVM_STATUS result{};
 BOOL ok=DeviceIoControl(d,IOCTL_SVM_UNMAP_PROCESS_RANGE,&request,sizeof(request),&result,sizeof(result),&bytes,nullptr);
 DWORD error=ok?ERROR_SUCCESS:GetLastError();
 if(ok){
  if(nptRangeMapped&&nptMappedPid==targetPid&&nptMappedAddress==hits[row].address){nptRangeMapped=false;nptMappedPid=0;nptMappedAddress=0;}
  std::wostringstream message;message<<L"NPT映射已解除：PID "<<targetPid<<L"；地址 0x"<<std::hex<<(unsigned long long)hits[row].address<<L"。Guest PTE/NPT leaf 已清除，影子頁與 MDL 已釋放。";
  Status(message.str());
 }else{
  Status(L"解除 NPT 映射失敗，Win32="+std::to_wstring(error));
 }
 CloseHandle(d);
}
void MapSelectedPageToNpt(){
 if(!hTarget||targetPid==0){Status(L"先附加目標程序");return;}
 int row=ListView_GetNextItem(hList,-1,LVNI_SELECTED);
 if(row<0||(size_t)row>=hits.size()){Status(L"先選取一筆地址結果");return;}
 const uintptr_t selectedAddress=hits[row].address;
 const uintptr_t pageBase=selectedAddress&~(uintptr_t)0xFFF;
 const uintptr_t pageOffset=selectedAddress-pageBase;
 if(nptRangeMapped){
  if(nptMappedPid==targetPid&&((nptMappedAddress&~(uintptr_t)0xFFF)==pageBase)){
   Status(L"此 4 KB 頁面已映射；請先驗證或解除映射，再選擇其他頁面。");
  }else{
   Status(L"目前已有一個 NPT 頁面映射；請先解除映射，避免覆蓋資源追蹤狀態。");
  }
  return;
 }
 if(hits[row].old.size()!=sizeof(ULONG)){
  Status(L"單地址 Shadow 管理目前要求選取 4-byte 整數結果。");
  return;
 }
 ULONG originalValue=0;
 unsigned char currentBytes[sizeof(ULONG)]{};
 if(!Read(selectedAddress,currentBytes,sizeof(currentBytes))){
  Status(L"讀取選取地址即時值失敗，Win32="+std::to_wstring(GetLastError()));return;
 }
 memcpy(&originalValue,currentBytes,sizeof(originalValue));
 wchar_t replacementText[128]{};GetWindowTextW(hWrite,replacementText,128);wchar_t* replacementEnd=nullptr;
 unsigned long replacement=wcstoul(replacementText,&replacementEnd,0);
 if(replacementEnd==replacementText||*replacementEnd||replacement>0xFFFFFFFFUL){Status(L"替換值格式錯誤");return;}
 if((selectedAddress&3)!=0){Status(L"Guest 32-bit 測試地址必須 4-byte 對齊；請選擇對齊的掃描結果。");return;}
 SVM_PROCESS_RANGE_REQUEST request{};request.ProcessId=targetPid;
 request.Address=(ULONG64)pageBase;request.Length=0x1000;
 request.TestAddress=(ULONG64)selectedAddress;
 request.ExpectedValue=originalValue;request.ReplacementValue=(ULONG)replacement;
 HANDLE d=CreateFileW(SVM_USER_DEVICE_PATH,GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
 if(d==INVALID_HANDLE_VALUE){Status(L"無法連接 SvmDriver，Win32="+std::to_wstring(GetLastError()));return;}
 DWORD bytes=0;SVM_STATUS state{};
 if(!DeviceIoControl(d,IOCTL_SVM_GET_STATUS,nullptr,0,&state,sizeof(state),&bytes,nullptr)){
  Status(L"讀取 Driver 狀態失敗，Win32="+std::to_wstring(GetLastError()));CloseHandle(d);return;
 }
 if((state.Flags&SVM_FLAG_VMCB_ALLOCATED)==0){
  if(!DeviceIoControl(d,IOCTL_SVM_ALLOCATE_VMCB,nullptr,0,&state,sizeof(state),&bytes,nullptr)){
   Status(L"配置 NPT 資源失敗，Win32="+std::to_wstring(GetLastError()));CloseHandle(d);return;
  }
  nptMapOwned=true;
 }
 SVM_STATUS result{};
 BOOL ok=DeviceIoControl(d,IOCTL_SVM_MAP_PROCESS_RANGE,&request,sizeof(request),&result,sizeof(result),&bytes,nullptr);
 DWORD error=ok?ERROR_SUCCESS:GetLastError();
 if(ok){
  nptRangeMapped=true;nptMappedPid=targetPid;nptMappedAddress=hits[row].address;nptMappedOriginalValue=originalValue;
  std::wostringstream message;
  message<<L"單地址 Shadow 頁面已準備：PID "<<targetPid
   <<L"；GVA=0x"<<std::hex<<(unsigned long long)selectedAddress
   <<L"；PageBase=0x"<<(unsigned long long)pageBase
   <<L"；Offset=0x"<<(unsigned long long)pageOffset
   <<L"；Original="<<std::dec<<originalValue
   <<L"；ShadowReplacement="<<replacement
   <<L"；頁面大小=4096 bytes。Guest payload 已準備，按「執行映射 Guest」進行一次驗證；不改變一般 Windows 執行緒。";
  Status(message.str());
 }else{
  Status(L"NPT頁面映射準備失敗，Win32="+std::to_wstring(error));
  if(nptMapOwned){SVM_STATUS ignored{};DeviceIoControl(d,IOCTL_SVM_FREE_VMCB,nullptr,0,&ignored,sizeof(ignored),&bytes,nullptr);nptMapOwned=false;}
 }
 CloseHandle(d);
}
constexpr UINT WM_GUEST_JOB_COMPLETE = WM_APP + 0x51;
struct GUEST_JOB_RESULT {
 DWORD ProcessId; uintptr_t Address; HWND Window; DWORD Win32Error; BOOL Passed; BOOL GuestPassed;
 BOOL HostReadValid; ULONG HostReadAfter; SVM_STATUS DriverResult;
 DWORD WorkerTid; WORD StartGroup; BYTE StartProcessor; WORD EndGroup; BYTE EndProcessor;
 ULONGLONG StartTick; ULONGLONG EndTick;
};
volatile LONG gGuestJobRunning = 0;

DWORD WINAPI GuestJobThreadProc(LPVOID parameter) {
 auto* job = static_cast<GUEST_JOB_RESULT*>(parameter);
 job->WorkerTid = GetCurrentThreadId();
 PROCESSOR_NUMBER cpu{};
 GetCurrentProcessorNumberEx(&cpu);
 job->StartGroup = cpu.Group; job->StartProcessor = cpu.Number;
 job->StartTick = GetTickCount64();
 HANDLE d = CreateFileW(SVM_USER_DEVICE_PATH, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
 if (d == INVALID_HANDLE_VALUE) job->Win32Error = GetLastError();
 else {
  DWORD bytes = 0;
  BOOL ok = DeviceIoControl(d, IOCTL_SVM_RUN_PROCESS_RANGE_TEST, nullptr, 0, &job->DriverResult, sizeof(job->DriverResult), &bytes, nullptr);
  job->Win32Error = ok ? ERROR_SUCCESS : GetLastError();
  job->GuestPassed = ok && job->DriverResult.NptTestPassed &&
   job->DriverResult.GuestReadValue == job->DriverResult.ShadowWriteValue &&
   job->DriverResult.OriginalValue != job->DriverResult.GuestReadValue;
  CloseHandle(d);
 }
 job->EndTick = GetTickCount64();
 GetCurrentProcessorNumberEx(&cpu);
 job->EndGroup = cpu.Group; job->EndProcessor = cpu.Number;
 PostMessageW(job->Window, WM_GUEST_JOB_COMPLETE, 0, reinterpret_cast<LPARAM>(job));
 return 0;
}

void StartMappedRangeGuestTest(HWND window) {
 if (!nptRangeMapped || !hTarget || targetPid != nptMappedPid) { Status(L"請先映射目前附加程序的單地址 Shadow 頁面"); return; }
 if (InterlockedCompareExchange(&gGuestJobRunning, 1, 0) != 0) { Status(L"已有 Guest 工作正在執行"); return; }
 auto* job = new (std::nothrow) GUEST_JOB_RESULT{};
 if (!job) { InterlockedExchange(&gGuestJobRunning, 0); Status(L"無法配置 Guest 工作結果"); return; }
 job->ProcessId = nptMappedPid; job->Address = nptMappedAddress; job->Window = window;
 HANDLE thread = CreateThread(nullptr, 0, GuestJobThreadProc, job, 0, nullptr);
 if (!thread) { DWORD error = GetLastError(); delete job; InterlockedExchange(&gGuestJobRunning, 0); Status(L"無法啟動 Guest 工作執行緒，Win32=" + std::to_wstring(error)); return; }
 CloseHandle(thread);
 Status(L"Guest 工作已提交：背景執行單次 VMRUN；完成後自動回報，不會阻塞 MemoryLab 操作介面。");
}
void WriteHit(){
 if(!hTarget){Status(L"尚未附加程序");return;}int r=ListView_GetNextItem(hList,-1,LVNI_SELECTED);
 if(r<0||(size_t)r>=hits.size()){Status(L"請選取一筆結果");return;}
 kind=(Kind)SendMessageW(hType,CB_GETCURSEL,0,0);wchar_t t[128]{};GetWindowTextW(hWrite,t,128);std::vector<unsigned char>b;if(!Parse(t,b)){Status(L"寫入值格式錯誤");return;}
 SIZE_T z=0;if(!WriteProcessMemory(hTarget,(LPVOID)hits[r].address,b.data(),b.size(),&z)||z!=b.size()){Status(L"寫入失敗，錯誤碼 "+std::to_wstring(GetLastError()));return;}
 // Read the target address back immediately; do not report success based on the write call alone.
 std::vector<unsigned char> verify(b.size());
 if(!Read(hits[r].address,verify.data(),verify.size())){Status(L"寫入呼叫已返回，但讀回驗證失敗，Win32="+std::to_wstring(GetLastError()));return;}
 if(memcmp(verify.data(),b.data(),b.size())!=0){
  hits[r].old=verify;ShowHits();ListView_SetItemState(hList,r,LVIS_SELECTED,LVIS_SELECTED);
  Status(L"寫入後讀回值不同：目標程序可能立即覆寫此地址；目前讀回="+Display(verify.data()));return;
 }
 hits[r].old=verify;ShowHits();ListView_SetItemState(hList,r,LVIS_SELECTED,LVIS_SELECTED);
 Status(L"寫入並讀回驗證成功：地址值="+Display(verify.data())+L"。這是一般程序記憶體寫入。");
}

HWND Label(HWND p,const wchar_t*s,int x,int y,int w);
std::wstring MonitorFilePath(const wchar_t* name){
 wchar_t path[MAX_PATH]{};DWORD n=GetModuleFileNameW(nullptr,path,MAX_PATH);if(!n||n>=MAX_PATH)return L"";
 std::wstring p(path);auto slash=p.find_last_of(L"\\/");if(slash==std::wstring::npos)return L"";
 return p.substr(0,slash+1)+name;
}
void CloseCapture(){
 if(gCapture){InterlockedExchange(&gCapture->Enabled,0);UnmapViewOfFile(gCapture);gCapture=nullptr;}
 if(hCaptureMapping){CloseHandle(hCaptureMapping);hCaptureMapping=nullptr;}
 gMonitorRead=0;gMonitorEvents.clear();
}
bool InjectMonitor(){
 if(!hTarget||!targetPid){Status(L"請先附加目標程序");return false;}
 if(!gCapture){
  wchar_t name[96]{};swprintf_s(name,L"Local\\MemoryLabCapture_%lu",targetPid);
  hCaptureMapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,(DWORD)sizeof(MLCAP_SHARED),name);
  if(!hCaptureMapping){Status(L"建立監控共享記憶體失敗，Win32="+std::to_wstring(GetLastError()));return false;}
  gCapture=static_cast<MLCAP_SHARED*>(MapViewOfFile(hCaptureMapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(MLCAP_SHARED)));
  if(!gCapture){Status(L"映射監控共享記憶體失敗，Win32="+std::to_wstring(GetLastError()));CloseHandle(hCaptureMapping);hCaptureMapping=nullptr;return false;}
  ZeroMemory(gCapture,sizeof(*gCapture));gCapture->Magic=MLCAP_MAGIC;gCapture->Version=MLCAP_VERSION;gCapture->Enabled=1;
  HANDLE query=OpenProcess(PROCESS_QUERY_INFORMATION|PROCESS_VM_READ,FALSE,targetPid);
  if(!query){Status(L"無法查詢目標程序架構，Win32="+std::to_wstring(GetLastError()));CloseCapture();return false;}
  BOOL wow64=FALSE;
  if(!IsWow64Process(query,&wow64)){DWORD e=GetLastError();CloseHandle(query);Status(L"辨識目標程序架構失敗，Win32="+std::to_wstring(e));CloseCapture();return false;}
  CloseHandle(query);
  std::wstring dll=MonitorFilePath(wow64?L"MemoryLabHook32.dll":L"MemoryLabHook.dll");
  if(dll.empty()||GetFileAttributesW(dll.c_str())==INVALID_FILE_ATTRIBUTES){Status(L"找不到對應架構 Hook DLL："+dll);CloseCapture();return false;}
  bool loaded=false;
  if(wow64){
   std::wstring helper=MonitorFilePath(L"MemoryLabInjector32.exe");
   if(GetFileAttributesW(helper.c_str())==INVALID_FILE_ATTRIBUTES){Status(L"找不到 32 位元載入助手："+helper);CloseCapture();return false;}
   std::wstring cmd=L"\""+helper+L"\" "+std::to_wstring(targetPid)+L" \""+dll+L"\"";
   STARTUPINFOW si{};si.cb=sizeof(si);PROCESS_INFORMATION pi{};
   std::vector<wchar_t> mutableCmd(cmd.begin(),cmd.end());mutableCmd.push_back(L'\0');
   if(!CreateProcessW(helper.c_str(),mutableCmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi)){
    DWORD e=GetLastError();Status(L"啟動 x86 載入助手失敗，Win32="+std::to_wstring(e));CloseCapture();return false;
   }
   DWORD wait=WaitForSingleObject(pi.hProcess,20000),code=0;
   if(wait==WAIT_TIMEOUT){
    TerminateProcess(pi.hProcess,ERROR_TIMEOUT);
    WaitForSingleObject(pi.hProcess,5000);
    Status(L"x86 載入助手逾時，已停止助手程序。");
   }else if(wait==WAIT_OBJECT_0&&GetExitCodeProcess(pi.hProcess,&code)){
    if(code==0)loaded=true;
    else Status(L"x86 載入助手失敗，ExitCode="+std::to_wstring(code));
   }else{
    Status(L"等待 x86 載入助手失敗，Win32="+std::to_wstring(GetLastError()));
   }
   CloseHandle(pi.hThread);CloseHandle(pi.hProcess);
  }else{
   HANDLE target=OpenProcess(PROCESS_CREATE_THREAD|PROCESS_QUERY_INFORMATION|PROCESS_VM_OPERATION|PROCESS_VM_WRITE,FALSE,targetPid);
   if(!target){Status(L"無法開啟 x64 目標程序，Win32="+std::to_wstring(GetLastError()));CloseCapture();return false;}
   SIZE_T bytes=(dll.size()+1)*sizeof(wchar_t);void* remote=VirtualAllocEx(target,nullptr,bytes,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE);
   if(remote){
    BOOL wrote=WriteProcessMemory(target,remote,dll.c_str(),bytes,nullptr);
    HMODULE kernel=GetModuleHandleW(L"kernel32.dll");auto load=reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(kernel,"LoadLibraryW"));
    HANDLE thread=wrote&&load?CreateRemoteThread(target,nullptr,0,load,remote,0,nullptr):nullptr;
    if(thread){DWORD wait=WaitForSingleObject(thread,15000),code=0;if(wait==WAIT_OBJECT_0&&GetExitCodeThread(thread,&code)&&code)loaded=true;CloseHandle(thread);}
    VirtualFreeEx(target,remote,0,MEM_RELEASE);
   }
   CloseHandle(target);
  }
  if(!loaded){Status(L"對應架構 IAT Hook 載入失敗；請確認本機測試程序可正常載入 DLL。");CloseCapture();return false;}
 }else InterlockedExchange(&gCapture->Enabled,1);
 return true;
}
void UpdateMonitorDetail(int row){
 if(row<0||(size_t)row>=gMonitorEvents.size())return;
 const auto&e=gMonitorEvents[row];std::wostringstream o;
 o<<L"API: "<<(e.ApiId==1?L"send":e.ApiId==2?L"sendto":e.ApiId==3?L"WSASend":e.ApiId==4?L"WSASendTo":L"unknown")<<L"\r\nSocket: 0x"<<std::hex<<e.SocketValue<<std::dec
  <<L"\r\nBuffer: 0x"<<e.BufferAddress<<L"\r\nRequested: "<<e.Requested<<L" bytes\r\nReturn: "<<e.Result<<L"\r\nCaptured: "<<e.Captured<<L" bytes\r\n\r\nHEX\r\n";
 for(DWORD i=0;i<e.Captured;++i){wchar_t b[8]{};swprintf_s(b,L"%02X ",e.Data[i]);o<<b;if((i+1)%16==0)o<<L"\r\n";}
 o<<L"\r\nASCII\r\n";for(DWORD i=0;i<e.Captured;++i){wchar_t c=(e.Data[i]>=32&&e.Data[i]<=126)?(wchar_t)e.Data[i]:L'.';o<<c;}
 SetWindowTextW(hMonitorDetail,o.str().c_str());
}
bool MonitorPassesFilter(const MLCAP_EVENT& e){
 int api=(int)SendMessageW(hMonitorApiFilter,CB_GETCURSEL,0,0);
 if(api==1&&e.ApiId!=1)return false;
 if(api==2&&e.ApiId!=2)return false;
 if(api==3&&e.ApiId!=3)return false;
 if(api==4&&e.ApiId!=4)return false;
 wchar_t minText[32]{},maxText[32]{},hexText[256]{},asciiText[256]{};
 GetWindowTextW(hMonitorMin,minText,32);GetWindowTextW(hMonitorMax,maxText,32);
 GetWindowTextW(hMonitorHex,hexText,256);GetWindowTextW(hMonitorAscii,asciiText,256);
 wchar_t* end=nullptr;
 if(minText[0]){unsigned long v=wcstoul(minText,&end,10);if(end==minText||e.Requested<v)return false;}
 if(maxText[0]){unsigned long v=wcstoul(maxText,&end,10);if(end==maxText||e.Requested>v)return false;}
 std::wstring hex,ascii;hex.reserve(e.Captured*3);ascii.reserve(e.Captured);
 for(DWORD i=0;i<e.Captured;++i){wchar_t b[4]{};swprintf_s(b,L"%02X",e.Data[i]);if(i)hex+=L' ';hex+=b;ascii+=(e.Data[i]>=32&&e.Data[i]<=126)?(wchar_t)e.Data[i]:L'.';}
 std::wstring hq=hexText,aq=asciiText;
 std::transform(hq.begin(),hq.end(),hq.begin(),[](wchar_t c){return (wchar_t)towupper(c);});
 std::transform(hex.begin(),hex.end(),hex.begin(),[](wchar_t c){return (wchar_t)towupper(c);});
 if(!hq.empty()&&hex.find(hq)==std::wstring::npos)return false;
 if(!aq.empty()&&ascii.find(aq)==std::wstring::npos)return false;
 return true;
}
void PollMonitor(){
 if(!gCapture||gCapture->Magic!=MLCAP_MAGIC||gCapture->Version!=MLCAP_VERSION)return;
 LONG end=InterlockedCompareExchange(&gCapture->WriteIndex,0,0);
 if(end-gMonitorRead>MLCAP_SLOTS)gMonitorRead=end-MLCAP_SLOTS;
 while(gMonitorRead<end){
  LONG index=gMonitorRead++;auto&src=gCapture->Events[(DWORD)index%MLCAP_SLOTS];
  if(InterlockedCompareExchange(&src.Ready,0,0)!=index+1)break;
  MLCAP_EVENT e{};memcpy(&e,&src,sizeof(e));
  if(InterlockedCompareExchange(&src.Ready,0,0)!=index+1)break;
  if(!MonitorPassesFilter(e))continue;
  if(gMonitorEvents.size()>=MLCAP_SLOTS){gMonitorEvents.erase(gMonitorEvents.begin());if(ListView_GetItemCount(hMonitorList)>0)ListView_DeleteItem(hMonitorList,0);}
  gMonitorEvents.push_back(e);
  int row=ListView_GetItemCount(hMonitorList);wchar_t t[32]{},sock[40]{},buf[40]{},len[32]{},ret[32]{};
  swprintf_s(t,L"%llu",e.Tick);swprintf_s(sock,L"0x%llX",(unsigned long long)e.SocketValue);swprintf_s(buf,L"0x%llX",(unsigned long long)e.BufferAddress);swprintf_s(len,L"%lu",e.Requested);swprintf_s(ret,L"%ld",e.Result);
  LVITEMW it{};it.mask=LVIF_TEXT;it.iItem=row;it.pszText=t;row=ListView_InsertItem(hMonitorList,&it);
  ListView_SetItemText(hMonitorList,row,1,(LPWSTR)(e.ApiId==1?L"send":e.ApiId==2?L"sendto":e.ApiId==3?L"WSASend":L"WSASendTo"));ListView_SetItemText(hMonitorList,row,2,sock);ListView_SetItemText(hMonitorList,row,3,buf);ListView_SetItemText(hMonitorList,row,4,len);ListView_SetItemText(hMonitorList,row,5,ret);
  if(row>=0){ListView_SetItemState(hMonitorList,row,LVIS_SELECTED,LVIS_SELECTED);UpdateMonitorDetail((int)gMonitorEvents.size()-1);}
 }
}
LRESULT CALLBACK MonitorProc(HWND h,UINT m,WPARAM w,LPARAM l){
 if(m==WM_CREATE){
  Label(h,L"API",8,8,28);hMonitorApiFilter=CreateWindowW(L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|CBS_DROPDOWNLIST,40,5,100,180,h,(HMENU)10,nullptr,nullptr);
  const wchar_t* apis[]={L"全部",L"send",L"sendto",L"WSASend",L"WSASendTo"};for(auto a:apis)SendMessageW(hMonitorApiFilter,CB_ADDSTRING,0,(LPARAM)a);SendMessageW(hMonitorApiFilter,CB_SETCURSEL,0,0);
  Label(h,L"最小包長",150,8,58);hMonitorMin=CreateWindowW(L"EDIT",L"",WS_CHILD|WS_VISIBLE|WS_BORDER|ES_NUMBER,210,5,55,24,h,(HMENU)11,nullptr,nullptr);
  Label(h,L"最大包長",274,8,58);hMonitorMax=CreateWindowW(L"EDIT",L"",WS_CHILD|WS_VISIBLE|WS_BORDER|ES_NUMBER,334,5,55,24,h,(HMENU)12,nullptr,nullptr);
  Label(h,L"Hex",400,8,28);hMonitorHex=CreateWindowW(L"EDIT",L"",WS_CHILD|WS_VISIBLE|WS_BORDER|ES_AUTOHSCROLL,430,5,130,24,h,(HMENU)13,nullptr,nullptr);
  Label(h,L"ASCII",570,8,38);hMonitorAscii=CreateWindowW(L"EDIT",L"",WS_CHILD|WS_VISIBLE|WS_BORDER|ES_AUTOHSCROLL,610,5,160,24,h,(HMENU)14,nullptr,nullptr);
  hMonitorClear=CreateWindowW(L"BUTTON",L"清除紀錄",WS_CHILD|WS_VISIBLE,8,36,82,25,h,(HMENU)15,nullptr,nullptr);
  hMonitorToggle=CreateWindowW(L"BUTTON",L"暫停擷取",WS_CHILD|WS_VISIBLE,98,36,90,25,h,(HMENU)16,nullptr,nullptr);
  hMonitorList=CreateWindowW(WC_LISTVIEWW,L"",WS_CHILD|WS_VISIBLE|WS_BORDER|LVS_REPORT|LVS_SINGLESEL|LVS_SHOWSELALWAYS,8,68,760,220,h,nullptr,nullptr,nullptr);
  ListView_SetExtendedListViewStyle(hMonitorList,LVS_EX_FULLROWSELECT|LVS_EX_GRIDLINES);
  const wchar_t* names[]={L"Tick (ms)",L"API",L"Socket",L"Buffer",L"Length",L"Return"};
  int widths[]={110,90,130,130,80,80};LVCOLUMNW c{};c.mask=LVCF_TEXT|LVCF_WIDTH;
  for(int i=0;i<6;++i){c.pszText=(LPWSTR)names[i];c.cx=widths[i];ListView_InsertColumn(hMonitorList,i,&c);}
  hMonitorDetail=CreateWindowW(L"EDIT",L"等待封包...",WS_CHILD|WS_VISIBLE|WS_BORDER|ES_MULTILINE|ES_AUTOVSCROLL|ES_READONLY|WS_VSCROLL|WS_HSCROLL,8,308,760,190,h,(HMENU)1,nullptr,nullptr);
  SetTimer(h,1,100,nullptr);return 0;
 }
 if(m==WM_SIZE){int wdt=LOWORD(l),hgt=HIWORD(l);if(hMonitorClear)MoveWindow(hMonitorClear,8,36,82,25,TRUE);if(hMonitorToggle)MoveWindow(hMonitorToggle,98,36,90,25,TRUE);if(hMonitorList)MoveWindow(hMonitorList,8,68,wdt-16,(hgt-360)/2+130,TRUE);if(hMonitorDetail)MoveWindow(hMonitorDetail,8,(hgt-360)/2+194,wdt-16,hgt-((hgt-360)/2+202)-8,TRUE);return 0;}
 if(m==WM_TIMER){PollMonitor();return 0;}
 if(m==WM_COMMAND){if(LOWORD(w)==15){gMonitorEvents.clear();ListView_DeleteAllItems(hMonitorList);SetWindowTextW(hMonitorDetail,L"已清除封包紀錄");return 0;}if(LOWORD(w)==16){LONG enabled=gCapture?InterlockedCompareExchange(&gCapture->Enabled,0,0):0;LONG next=enabled?0:1;if(gCapture)InterlockedExchange(&gCapture->Enabled,next);SetWindowTextW(hMonitorToggle,next?L"暫停擷取":L"繼續擷取");return 0;}}
 if(m==WM_NOTIFY&&((LPNMHDR)l)->hwndFrom==hMonitorList&&((LPNMHDR)l)->code==LVN_ITEMCHANGED){int r=ListView_GetNextItem(hMonitorList,-1,LVNI_SELECTED);UpdateMonitorDetail(r);return 0;}
 if(m==WM_CLOSE){if(gCapture)InterlockedExchange(&gCapture->Enabled,0);ShowWindow(h,SW_HIDE);if(hMonitorCheck)SendMessageW(hMonitorCheck,BM_SETCHECK,BST_UNCHECKED,0);return 0;}
 if(m==WM_DESTROY){KillTimer(h,1);return 0;}
 return DefWindowProcW(h,m,w,l);
}
bool ShowMonitorWindow(){
 static bool registered=false;
 if(!registered){WNDCLASSW wc{};wc.lpfnWndProc=MonitorProc;wc.hInstance=GetModuleHandleW(nullptr);wc.hCursor=LoadCursor(nullptr,IDC_ARROW);wc.hbrBackground=(HBRUSH)(COLOR_WINDOW+1);wc.lpszClassName=L"MemoryLabPacketMonitor";if(!RegisterClassW(&wc)&&GetLastError()!=ERROR_CLASS_ALREADY_EXISTS)return false;registered=true;}
 if(!hMonitorWindow)hMonitorWindow=CreateWindowExW(WS_EX_TOOLWINDOW,L"MemoryLabPacketMonitor",L"MemoryLab - Send API 封包監控",WS_OVERLAPPEDWINDOW|WS_VISIBLE,CW_USEDEFAULT,CW_USEDEFAULT,820,620,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
 else ShowWindow(hMonitorWindow,SW_SHOW);
 return hMonitorWindow!=nullptr;
}
void ToggleMonitor(){
 bool enabled=SendMessageW(hMonitorCheck,BM_GETCHECK,0,0)==BST_CHECKED;
 if(enabled){if(!InjectMonitor()){SendMessageW(hMonitorCheck,BM_SETCHECK,BST_UNCHECKED,0);return;}if(!ShowMonitorWindow()){Status(L"監控視窗建立失敗");return;}Status(L"Send IAT 監控已啟動；目前支援 send / sendto / WSASend / WSASendTo。");}
 else {if(gCapture)InterlockedExchange(&gCapture->Enabled,0);if(hMonitorWindow)ShowWindow(hMonitorWindow,SW_HIDE);Status(L"封包監控已暫停；Hook 保留至目標程序結束。");}
}

HWND Label(HWND p,const wchar_t*s,int x,int y,int w){return CreateWindowW(L"STATIC",s,WS_CHILD|WS_VISIBLE,x,y,w,24,p,nullptr,nullptr,nullptr);}
HWND Button(HWND p,const wchar_t*s,int id,int x,int y,int w){return CreateWindowW(L"BUTTON",s,WS_CHILD|WS_VISIBLE,x,y,w,27,p,(HMENU)(INT_PTR)id,nullptr,nullptr);}
LRESULT CALLBACK Proc(HWND h,UINT m,WPARAM w,LPARAM l){
 if(m==WM_CREATE){
  Label(h,L"程序",12,14,45);hProc=CreateWindowW(L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|CBS_DROPDOWNLIST|WS_VSCROLL,58,10,330,300,h,(HMENU)C_PROCESS,nullptr,nullptr);
  Button(h,L"重新整理",C_REFRESH,396,10,82);Button(h,L"附加",C_ATTACH,484,10,65);Button(h,L"執行 NPT 測試",C_NPTTEST,556,10,110);
  Label(h,L"類型",12,52,45);hType=CreateWindowW(L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|CBS_DROPDOWNLIST,58,48,105,150,h,(HMENU)C_TYPE,nullptr,nullptr);
  const wchar_t*ts[]={L"Byte",L"4 Bytes",L"8 Bytes",L"Float",L"Double"};for(auto s:ts)SendMessageW(hType,CB_ADDSTRING,0,(LPARAM)s);SendMessageW(hType,CB_SETCURSEL,1,0);
  Label(h,L"搜尋值",176,52,55);hValue=CreateWindowW(L"EDIT",L"10",WS_CHILD|WS_VISIBLE|WS_BORDER,232,48,90,25,h,(HMENU)C_VALUE,nullptr,nullptr);
  Button(h,L"首次掃描",C_FIRST,332,47,90);
  Label(h,L"再次條件",12,88,60);hFilter=CreateWindowW(L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|CBS_DROPDOWNLIST,75,84,125,150,h,(HMENU)C_FILTER,nullptr,nullptr);
  const wchar_t*fs[]={L"精確數值",L"已變更",L"未變更",L"增加",L"減少"};for(auto s:fs)SendMessageW(hFilter,CB_ADDSTRING,0,(LPARAM)s);SendMessageW(hFilter,CB_SETCURSEL,0,0);
  Button(h,L"再次掃描",C_NEXT,210,83,90);Label(h,L"寫入",316,88,38);hWrite=CreateWindowW(L"EDIT",L"999",WS_CHILD|WS_VISIBLE|WS_BORDER,354,84,75,25,h,(HMENU)C_WRITEVAL,nullptr,nullptr);
  Button(h,L"寫入選取",C_WRITE,438,83,90);Button(h,L"隔離 Guest 測試",C_NPTVALUE,536,83,110);Button(h,L"NPT映射頁",C_NPTMAP,675,10,110);Button(h,L"解除 NPT 映射",C_NPTUNMAP,675,83,110);Button(h,L"檢查執行緒",C_THREADS,675,47,110);Button(h,L"提交 Guest 工作",C_NPTRUN,675,120,110);Button(h,L"寫入並驗證",C_SHADOWWRITE,675,156,110);
  Label(h,L"指定地址",12,124,48);hAddress=CreateWindowW(L"EDIT",L"0x",WS_CHILD|WS_VISIBLE|WS_BORDER|ES_AUTOHSCROLL,64,120,210,25,h,(HMENU)C_ADDRESS,nullptr,nullptr);Button(h,L"查詢地址",C_ADDRSEARCH,284,119,90);hMonitorCheck=CreateWindowW(L"BUTTON",L"監控封包",WS_CHILD|WS_VISIBLE|BS_AUTOCHECKBOX,400,120,100,25,h,(HMENU)C_MONITOR,nullptr,nullptr);Button(h,L"連續 Guest 驗證",C_NPTSTART,510,119,125);Button(h,L"停止",C_NPTSTOP,640,119,65);
  Label(h,L"目標 TID",12,158,58);hThreadSelect=CreateWindowW(L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|CBS_DROPDOWNLIST|WS_VSCROLL,72,153,260,220,h,(HMENU)C_TIDSELECT,nullptr,nullptr);Button(h,L"更新 TID",C_THREADS,342,152,90);
  hList=CreateWindowW(WC_LISTVIEWW,L"",WS_CHILD|WS_VISIBLE|WS_BORDER|LVS_REPORT|LVS_SINGLESEL|LVS_SHOWSELALWAYS,12,187,760,340,h,(HMENU)C_LIST,nullptr,nullptr);
  ListView_SetExtendedListViewStyle(hList,LVS_EX_FULLROWSELECT|LVS_EX_GRIDLINES);
  LVCOLUMNW c{};c.mask=LVCF_TEXT|LVCF_WIDTH;c.pszText=(LPWSTR)L"Address";c.cx=240;ListView_InsertColumn(hList,0,&c);c.pszText=(LPWSTR)L"Value";c.cx=180;ListView_InsertColumn(hList,1,&c);
  hStatus=CreateWindowW(L"EDIT",L"就緒",WS_CHILD|WS_VISIBLE|WS_BORDER|ES_MULTILINE|ES_AUTOVSCROLL|ES_READONLY|WS_VSCROLL,12,535,760,70,h,(HMENU)C_STATUS,nullptr,nullptr);
  SendMessageW(hStatus,EM_SETLIMITTEXT,0,0);
  Refresh();return 0;
 }
 if(m==WM_GUEST_JOB_COMPLETE){
  auto* job = reinterpret_cast<GUEST_JOB_RESULT*>(l);
  if(job){
   // Independently read the target process after Guest execution. This verifies
   // that the Guest shadow operation did not write the replacement back to Host.
   SIZE_T hostBytes = 0;
   job->HostReadValid = hTarget != nullptr &&
    ReadProcessMemory(hTarget, reinterpret_cast<LPCVOID>(job->Address),
     &job->HostReadAfter, sizeof(job->HostReadAfter), &hostBytes) &&
    hostBytes == sizeof(job->HostReadAfter);
   job->Passed = job->GuestPassed && job->HostReadValid &&
    job->HostReadAfter == job->DriverResult.OriginalValue;
   std::wostringstream message;
   if(job->Passed){
    message<<L"雙視圖驗證 PASS：PID "<<job->ProcessId<<L"；GVA=0x"<<std::hex<<(unsigned long long)job->Address<<std::dec
     <<L"；Guest Read="<<job->DriverResult.GuestReadValue<<L"；Guest Shadow="<<job->DriverResult.ShadowWriteValue
     <<L"；Host Original(before)="<<job->DriverResult.OriginalValue
     <<L"；Host Read(after)="<<job->HostReadAfter<<L"。Guest 視圖與 Host 原始記憶體分離，未回寫。"
     <<L" Worker TID="<<job->WorkerTid<<L"；CPU G"<<job->StartGroup<<L":N"<<(unsigned)job->StartProcessor
     <<L" -> G"<<job->EndGroup<<L":N"<<(unsigned)job->EndProcessor
     <<L"；耗時="<<(job->EndTick-job->StartTick)<<L" ms。";
   } else {
    message<<L"雙視圖驗證未通過：Win32="<<job->Win32Error
     <<L" GuestPassed="<<job->GuestPassed
     <<L" GuestRead="<<job->DriverResult.GuestReadValue
     <<L" Shadow="<<job->DriverResult.ShadowWriteValue
     <<L" HostOriginal(before)="<<job->DriverResult.OriginalValue;
    if(job->HostReadValid) message<<L" HostRead(after)="<<job->HostReadAfter;
    else message<<L" HostRead(after)=讀取失敗";
   }
   Status(message.str()); delete job;
  }
  InterlockedExchange(&gGuestJobRunning,0); return 0;
 }
 if(m==WM_CLOSE && InterlockedCompareExchange(&gGuestJobRunning,0,0)!=0){ Status(L"Guest 工作尚在執行；請等候完成回報後再關閉 MemoryLab。"); return 0; }
 if(m==WM_SIZE){
  int width=LOWORD(l),height=HIWORD(l);
  int statusTop=(std::max)(535,height-94);
  if(hThreadSelect)MoveWindow(hThreadSelect,72,153,260,220,TRUE);if(hList)MoveWindow(hList,12,187,(std::max)(200,width-24),(std::max)(100,statusTop-195),TRUE);
  if(hStatus)MoveWindow(hStatus,12,statusTop,(std::max)(200,width-24),(std::max)(55,height-statusTop-12),TRUE);
  return 0;
 }
 if(m==WM_COMMAND){if(InterlockedCompareExchange(&gGuestJobRunning,0,0)!=0 && (LOWORD(w)==C_ATTACH || LOWORD(w)==C_REFRESH || LOWORD(w)==C_NPTMAP || LOWORD(w)==C_NPTUNMAP || LOWORD(w)==C_NPTRUN || LOWORD(w)==C_SHADOWWRITE)){Status(L"Guest 工作執行中，請等候完成後再變更目標或 NPT 映射。");return 0;}switch(LOWORD(w)){case C_NPTSTART:if(!hTarget||ListView_GetNextItem(hList,-1,LVNI_SELECTED)<0){Status(L"請先附加程序並選取 4-byte 目標值");return 0;}if(!nptWorkloadRunning){nptWorkloadRunning=true;Status(L"Guest 連續讀取驗證執行中：單次 VMRUN 內讀取 10,000 次，不會每秒重建 NPT。");RunNptProcessValueTest();nptWorkloadRunning=false;}return 0;case C_NPTSTOP:if(nptWorkloadRunning){Status(L"目前 Guest 驗證正在執行；本次為有限次數工作，不會中斷 VMRUN。");}else{Status(L"目前沒有執行中的 Guest 驗證。");}return 0;case C_REFRESH:Refresh();return 0;case C_ATTACH:Attach();return 0;case C_FIRST:FirstScan();return 0;case C_NEXT:NextScan();return 0;case C_WRITE:WriteHit();return 0;case C_NPTTEST:RunNptTest();return 0;case C_NPTVALUE:RunNptProcessValueTest();return 0;case C_NPTMAP:MapSelectedPageToNpt();return 0;case C_NPTUNMAP:UnmapSelectedPageFromNpt();return 0;case C_THREADS:ListTargetThreads();return 0;case C_TIDSELECT:if(HIWORD(w)==CBN_SELCHANGE){DWORD tid=GetSelectedTargetTid();Status(tid?L"已選取目標 TID="+std::to_wstring(tid)+L"（僅作識別選取，不會改動執行緒）。":L"請先更新執行緒清單");}return 0;case C_NPTRUN:StartMappedRangeGuestTest(h);return 0;case C_SHADOWWRITE:if(WriteSelectedShadowValue())StartMappedRangeGuestTest(h);return 0;case C_ADDRSEARCH:SearchAddress();return 0;case C_MONITOR:ToggleMonitor();return 0;case C_TYPE:if(HIWORD(w)==CBN_SELCHANGE){hits.clear();baseline=false;ListView_DeleteAllItems(hList);}return 0;}}
 if(m==WM_DESTROY){nptWorkloadRunning=false;ReleaseNptResources();CloseCapture();if(hMonitorWindow)DestroyWindow(hMonitorWindow);if(hTarget)CloseHandle(hTarget);hTarget=nullptr;targetPid=0;PostQuitMessage(0);return 0;}return DefWindowProcW(h,m,w,l);
}
int WINAPI wWinMain(HINSTANCE inst,HINSTANCE,PWSTR,int show){
 INITCOMMONCONTROLSEX x{sizeof(x),ICC_LISTVIEW_CLASSES};InitCommonControlsEx(&x);
 WNDCLASSEXW c{sizeof(c)};c.lpfnWndProc=Proc;c.hInstance=inst;c.hCursor=LoadCursor(nullptr,IDC_ARROW);c.hbrBackground=(HBRUSH)(COLOR_WINDOW+1);c.lpszClassName=L"SvmMemoryLab";
 if(!RegisterClassExW(&c))return 1;HWND h=CreateWindowExW(0,c.lpszClassName,L"SVM Memory Lab - CE Style Scanner",WS_OVERLAPPEDWINDOW,CW_USEDEFAULT,CW_USEDEFAULT,800,620,nullptr,nullptr,inst,nullptr);
 if(!h)return 1;ShowWindow(h,show);UpdateWindow(h);MSG msg{};while(GetMessageW(&msg,nullptr,0,0)>0){TranslateMessage(&msg);DispatchMessageW(&msg);}return (int)msg.wParam;
}