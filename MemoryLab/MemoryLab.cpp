#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include "..\\include\\SvmShared.h"
#include <TlHelp32.h>
#include <CommCtrl.h>
#include <cstdint>
#include <cwchar>
#include <climits>
#include <cerrno>
#include <utility>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <sstream>
#include <iomanip>
#pragma comment(lib, "Comctl32.lib")

enum { C_PROCESS=1001,C_REFRESH,C_ATTACH,C_TYPE,C_VALUE,C_FIRST,C_FILTER,C_NEXT,C_WRITEVAL,C_WRITE,C_NPTTEST,C_NPTVALUE,C_LIST,C_STATUS,C_NPTMAP,C_ADDRESS,C_ADDRSEARCH,C_NPTUNMAP };
enum class Kind { U8,I32,I64,F32,F64 };
enum class Mode { Exact,Changed,Same,Increased,Decreased };
struct Hit { uintptr_t address; std::vector<unsigned char> old; };
HWND hProc,hType,hValue,hFilter,hWrite,hList,hStatus,hAddress;
HANDLE hTarget=nullptr; DWORD targetPid=0; Kind kind=Kind::I32;
std::vector<Hit> hits; bool baseline=false; bool nptMapOwned=false; bool nptRangeMapped=false; DWORD nptMappedPid=0; uintptr_t nptMappedAddress=0;
constexpr size_t MAX_HITS=100000, CHUNK=1<<20;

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
  nptRangeMapped=false;nptMappedPid=0;nptMappedAddress=0;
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
void Attach(){
 int i=(int)SendMessageW(hProc,CB_GETCURSEL,0,0);if(i<0){Status(L"先選程序");return;}
 DWORD pid=(DWORD)SendMessageW(hProc,CB_GETITEMDATA,i,0);
 HANDLE h=OpenProcess(PROCESS_QUERY_INFORMATION|PROCESS_VM_READ|PROCESS_VM_WRITE|PROCESS_VM_OPERATION,FALSE,pid);
 if(!h){Status(L"附加失敗，Win32="+std::to_wstring(GetLastError()));return;}
 if(!ClearTarget()){CloseHandle(h);return;}hTarget=h;targetPid=pid;Status(L"已附加 PID "+std::to_wstring(pid));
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
   for(uintptr_t a=base;a<end&&hits.size()<MAX_HITS;){
    SIZE_T ask=(SIZE_T)(std::min)(uintptr_t(CHUNK),end-a),got=0;
    if(ReadProcessMemory(hTarget,(LPCVOID)a,b.data(),ask,&got)&&got>=n)
     for(SIZE_T k=0;k+n<=got&&hits.size()<MAX_HITS;++k)if(!memcmp(b.data()+k,want.data(),n)){Hit h{};h.address=a+k;h.old.assign(b.begin()+k,b.begin()+k+n);hits.push_back(std::move(h));}
    a+=ask;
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
  if(result.NptEnabled&&result.NptTestPassed&&result.GuestReadValue==999&&result.ShadowWriteValue==777&&result.OriginalValue==100){
   Status(L"隔離 Guest NPT PASS：Guest 讀取 999、Shadow 寫入 777、Host Original 保持 100；不代表目標程序執行緒已改讀影子頁。");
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
 if(ok&&result.NptTestPassed&&result.GuestReadValue==expected&&result.ShadowWriteValue==(ULONG)replacement&&result.OriginalValue==expected){
  std::wostringstream message;message<<L"隔離 Guest 雙視圖 PASS：目標 PID "<<targetPid<<L" 的頁面已作為測試輸入；Guest Original="<<result.GuestReadValue<<L"；Guest Shadow="<<result.ShadowWriteValue<<L"；Host Original="<<result.OriginalValue<<L"。注意：目標程序本身未在 Guest 執行，遊戲讀取仍是原始視圖。";Status(message.str());
 }else{
  std::wostringstream message;message<<L"隔離 Guest 雙視圖測試失敗：Win32="<<error<<L" Passed="<<result.NptTestPassed<<L" GuestOriginal="<<result.GuestReadValue<<L" GuestShadow="<<result.ShadowWriteValue<<L" HostOriginal="<<result.OriginalValue<<L" Expected="<<expected<<L" Replacement="<<replacement;Status(message.str());
 }
 if(ownAllocation){SVM_STATUS ignored{};DeviceIoControl(d,IOCTL_SVM_FREE_VMCB,nullptr,0,&ignored,sizeof(ignored),&bytes,nullptr);}
 CloseHandle(d);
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
 SVM_PROCESS_RANGE_REQUEST request{};request.ProcessId=targetPid;
 request.Address=(ULONG64)hits[row].address;request.Length=1;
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
  nptRangeMapped=true;nptMappedPid=targetPid;nptMappedAddress=hits[row].address;
  std::wostringstream message;message<<L"NPT頁面映射已準備：PID "<<targetPid<<L"；地址 0x"<<std::hex<<(unsigned long long)hits[row].address<<L"。這是 Guest 影子映射準備，尚未改變遊戲執行緒的讀取。";
  Status(message.str());
 }else{
  Status(L"NPT頁面映射準備失敗，Win32="+std::to_wstring(error));
  if(nptMapOwned){SVM_STATUS ignored{};DeviceIoControl(d,IOCTL_SVM_FREE_VMCB,nullptr,0,&ignored,sizeof(ignored),&bytes,nullptr);nptMapOwned=false;}
 }
 CloseHandle(d);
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
  Button(h,L"寫入選取",C_WRITE,438,83,90);Button(h,L"隔離 Guest 測試",C_NPTVALUE,536,83,110);Button(h,L"NPT映射頁",C_NPTMAP,675,10,110);Button(h,L"解除 NPT 映射",C_NPTUNMAP,675,83,110);
  Label(h,L"指定地址",12,124,48);hAddress=CreateWindowW(L"EDIT",L"0x",WS_CHILD|WS_VISIBLE|WS_BORDER|ES_AUTOHSCROLL,64,120,210,25,h,(HMENU)C_ADDRESS,nullptr,nullptr);Button(h,L"查詢地址",C_ADDRSEARCH,284,119,90);
  hList=CreateWindowW(WC_LISTVIEWW,L"",WS_CHILD|WS_VISIBLE|WS_BORDER|LVS_REPORT|LVS_SINGLESEL|LVS_SHOWSELALWAYS,12,154,760,373,h,(HMENU)C_LIST,nullptr,nullptr);
  ListView_SetExtendedListViewStyle(hList,LVS_EX_FULLROWSELECT|LVS_EX_GRIDLINES);
  LVCOLUMNW c{};c.mask=LVCF_TEXT|LVCF_WIDTH;c.pszText=(LPWSTR)L"Address";c.cx=240;ListView_InsertColumn(hList,0,&c);c.pszText=(LPWSTR)L"Value";c.cx=180;ListView_InsertColumn(hList,1,&c);
  hStatus=CreateWindowW(L"EDIT",L"就緒",WS_CHILD|WS_VISIBLE|WS_BORDER|ES_MULTILINE|ES_AUTOVSCROLL|ES_READONLY|WS_VSCROLL,12,535,760,70,h,(HMENU)C_STATUS,nullptr,nullptr);
  SendMessageW(hStatus,EM_SETLIMITTEXT,0,0);
  Refresh();return 0;
 }
 if(m==WM_SIZE){
  int width=LOWORD(l),height=HIWORD(l);
  int statusTop=(std::max)(535,height-94);
  if(hList)MoveWindow(hList,12,154,(std::max)(200,width-24),(std::max)(100,statusTop-162),TRUE);
  if(hStatus)MoveWindow(hStatus,12,statusTop,(std::max)(200,width-24),(std::max)(55,height-statusTop-12),TRUE);
  return 0;
 }
 if(m==WM_COMMAND){switch(LOWORD(w)){case C_REFRESH:Refresh();return 0;case C_ATTACH:Attach();return 0;case C_FIRST:FirstScan();return 0;case C_NEXT:NextScan();return 0;case C_WRITE:WriteHit();return 0;case C_NPTTEST:RunNptTest();return 0;case C_NPTVALUE:RunNptProcessValueTest();return 0;case C_NPTMAP:MapSelectedPageToNpt();return 0;case C_NPTUNMAP:UnmapSelectedPageFromNpt();return 0;case C_ADDRSEARCH:SearchAddress();return 0;case C_TYPE:if(HIWORD(w)==CBN_SELCHANGE){hits.clear();baseline=false;ListView_DeleteAllItems(hList);}return 0;}}
 if(m==WM_DESTROY){ReleaseNptResources();if(hTarget)CloseHandle(hTarget);hTarget=nullptr;targetPid=0;PostQuitMessage(0);return 0;}return DefWindowProcW(h,m,w,l);
}
int WINAPI wWinMain(HINSTANCE inst,HINSTANCE,PWSTR,int show){
 INITCOMMONCONTROLSEX x{sizeof(x),ICC_LISTVIEW_CLASSES};InitCommonControlsEx(&x);
 WNDCLASSEXW c{sizeof(c)};c.lpfnWndProc=Proc;c.hInstance=inst;c.hCursor=LoadCursor(nullptr,IDC_ARROW);c.hbrBackground=(HBRUSH)(COLOR_WINDOW+1);c.lpszClassName=L"SvmMemoryLab";
 if(!RegisterClassExW(&c))return 1;HWND h=CreateWindowExW(0,c.lpszClassName,L"SVM Memory Lab - CE Style Scanner",WS_OVERLAPPEDWINDOW,CW_USEDEFAULT,CW_USEDEFAULT,800,620,nullptr,nullptr,inst,nullptr);
 if(!h)return 1;ShowWindow(h,show);UpdateWindow(h);MSG msg{};while(GetMessageW(&msg,nullptr,0,0)>0){TranslateMessage(&msg);DispatchMessageW(&msg);}return (int)msg.wParam;
}