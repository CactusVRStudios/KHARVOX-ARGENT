#pragma once
// Diagnostic only (extended logging). Attributes long vkWaitForFences calls:
// who waited (thread, call stack), which submit signals the fence (queue
// family, thread, age, semaphore waits), and where the wait sits relative to
// the frame's acquire (xrWaitFrame) and present. No behavior change.
#include "Diagnostics.h"
#include <vulkan/vulkan.h>
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <condition_variable>
#include <thread>
#include <functional>
#include <deque>
#include <memory>
#include <cstdlib>
#include <cstdio>

namespace argent {
void log(const std::string&);
namespace fencetrace {
using Clock=std::chrono::steady_clock;
inline int64_t nowNs(){return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();}
struct Submit{int64_t at{};DWORD tid{};uint32_t family{},waits{},commands{},signals{};uint64_t serial{};bool acquireWait{};};
inline std::mutex acquireMutex;inline VkSemaphore acquireSems[8]{};inline unsigned acquireNext{};
inline void noteAcquireSemaphore(VkSemaphore s){if(!s)return;std::lock_guard<std::mutex> l(acquireMutex);acquireSems[acquireNext++%8]=s;}
inline bool isAcquireSemaphore(VkSemaphore s){std::lock_guard<std::mutex> l(acquireMutex);for(auto a:acquireSems)if(a&&a==s)return true;return false;}
inline std::mutex mutex;
inline std::unordered_map<VkFence,Submit> fences;
inline std::atomic<uint64_t> submitSerial{};
inline std::atomic<int64_t> acquireStartNs{},acquireEndNs{},presentNs{};
inline std::atomic<DWORD> acquireTid{},presentTid{};
inline std::atomic<uint64_t> longWaits{};
inline bool on(){return extendedLogging();}
inline double ms(int64_t a,int64_t b){return a&&b?double(b-a)/1e6:-1.;}

// Submit provenance (extended logging only). Every queue submission that passes
// through the layer (game, SteamVR runtime, ARGENT's XR copy) is recorded with
// its queue, thread, calling module and semaphores. A long fence wait then
// prints which submission signalled each semaphore the waited batch depended
// on (two levels), plus every submission in the 45 ms before the wait.
struct SubmitRec{int64_t at{};DWORD tid{};uint32_t family{UINT32_MAX},index{UINT32_MAX};uint16_t waits{},cmds{},signals{};
 VkSemaphore w[4]{};VkSemaphore sg[4]{};char caller[56]{};uint64_t serial{};bool fenced{};std::string census;uint64_t from[4]{};};
inline std::mutex recMutex;inline SubmitRec recs[1024];inline uint64_t recSerial{};
inline std::unordered_map<VkSemaphore,uint64_t> signaler;
inline std::unordered_map<VkFence,uint64_t> fenceRec;
inline std::string callerModule(){
 void* stack[12]{};const auto frames=RtlCaptureStackBackTrace(2,12,stack,nullptr);
 for(USHORT i=0;i<frames;++i){
  HMODULE module{};wchar_t path[MAX_PATH]{};
  if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,reinterpret_cast<LPCWSTR>(stack[i]),&module)||!module)continue;
  GetModuleFileNameW(module,path,MAX_PATH);std::wstring name(path);const auto slash=name.find_last_of(L"\\/");if(slash!=std::wstring::npos)name.erase(0,slash+1);
  if(name==L"ArgentLayer.dll"||name==L"vulkan-1.dll")continue;
  std::string narrow;for(auto c:name)narrow+=c<128?char(c):'_';
  char offset[24]{};snprintf(offset,sizeof(offset),"+0x%llx",static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(stack[i])-reinterpret_cast<uintptr_t>(module)));
  return narrow+offset;
 }
 return "ArgentLayer";
}
// batches: count, waits per batch, signals per batch. Called before the driver submit.
inline uint64_t record(uint32_t family,uint32_t index,uint32_t n,const VkSubmitInfo* p,VkFence fence,const char* who=nullptr,std::string census={}){
 if(!on())return 0;
 SubmitRec r{};r.at=nowNs();r.tid=GetCurrentThreadId();r.family=family;r.index=index;r.fenced=fence!=VK_NULL_HANDLE;
 uint32_t wi{},si{};
 for(uint32_t b=0;b<n;++b){r.waits+=uint16_t(p[b].waitSemaphoreCount);r.cmds+=uint16_t(p[b].commandBufferCount);r.signals+=uint16_t(p[b].signalSemaphoreCount);
  for(uint32_t k=0;k<p[b].waitSemaphoreCount&&wi<4;++k)r.w[wi++]=p[b].pWaitSemaphores[k];
  for(uint32_t k=0;k<p[b].signalSemaphoreCount&&si<4;++k)r.sg[si++]=p[b].pSignalSemaphores[k];}
 const auto caller=who?std::string(who):callerModule();strncpy_s(r.caller,caller.c_str(),_TRUNCATE);r.census=std::move(census);
 std::lock_guard<std::mutex> lock(recMutex);for(uint32_t k=0;k<wi;++k){const auto it=signaler.find(r.w[k]);if(it!=signaler.end())r.from[k]=it->second;}
 r.serial=++recSerial;recs[r.serial%1024]=r;
 for(uint32_t k=0;k<si;++k)signaler[r.sg[k]]=r.serial;
 if(fence)fenceRec[fence]=r.serial;
 if(signaler.size()>4096)signaler.clear();
 if(fenceRec.size()>4096)fenceRec.clear();
 return r.serial;
}

// Queue completion times (extended logging only). After a traced game batch the
// layer submits an empty, fence-only batch on the same queue; that fence fires
// when everything queued before it has finished. A watcher thread records the
// time, so a long wait can show when each recent batch actually completed.
struct DoneFns{VkDevice device{};PFN_vkCreateFence create{};PFN_vkWaitForFences wait{};PFN_vkGetFenceStatus status{};PFN_vkResetFences reset{};PFN_vkDestroyFence destroy{};};
inline std::mutex doneMutex;inline std::condition_variable doneCv;inline DoneFns doneFns{};
inline std::vector<std::pair<VkFence,uint64_t>> donePending;inline std::vector<VkFence> doneFree;
inline std::unordered_map<uint64_t,int64_t> doneAt;
using ProbeReader=std::function<std::string(bool,double)>;
inline std::unordered_map<uint64_t,ProbeReader> doneReaders;
inline std::thread* doneThread{};inline bool doneStopping{};
inline void doneWatcher(){
 for(;;){
  std::vector<std::pair<VkFence,uint64_t>> pending;DoneFns f;
  {std::unique_lock<std::mutex> lock(doneMutex);
   doneCv.wait(lock,[]{return !donePending.empty()||doneStopping;});if(doneStopping)return;pending=donePending;f=doneFns;}
  std::vector<VkFence> list;for(auto& p:pending)list.push_back(p.first);
  f.wait(f.device,uint32_t((std::min)(list.size(),size_t(64))),list.data(),VK_FALSE,2000000ULL);
  const auto now=nowNs();std::vector<VkFence> finished;
  for(auto& p:pending)if(f.status(f.device,p.first)==VK_SUCCESS){finished.push_back(p.first);
   ProbeReader reader;{std::lock_guard<std::mutex> lock(doneMutex);const auto it=doneReaders.find(p.second);if(it!=doneReaders.end()){reader=std::move(it->second);doneReaders.erase(it);}}
   const std::string detail=reader?reader(true,0.):std::string();
   std::vector<std::string> lines;
   {std::lock_guard<std::mutex> lock(recMutex);doneAt[p.second]=now;if(doneAt.size()>4096)doneAt.clear();
    // Graphics batches: keep the last few probe results as context for the next
    // slow compute batch; log one on its own if it executed for 9 ms or more.
    static std::deque<std::string> graphicsContext;static uint64_t fastSeen{},slowSeen{};
    const auto& rr=recs[p.second%1024];
    if(rr.serial==p.second){
     const double ms=double(now-rr.at)/1e6;char head[200]{};
     snprintf(head,sizeof(head),"q=%u.%u cmds=%u by=%s submitToDone=%.2f ",rr.family,rr.index,rr.cmds,rr.caller,ms);
     std::string sources;for(unsigned k=0;k<4&&rr.from[k];++k){const auto& src=recs[rr.from[k]%1024];if(src.serial!=rr.from[k])continue;const auto d=doneAt.find(src.serial);char item[160]{};
      snprintf(item,sizeof(item)," w%u=%u.%u:%s:doneAfterSubmit=%s",k,src.family,src.index,src.caller,d==doneAt.end()?"-":std::to_string(double(d->second-rr.at)/1e6).c_str());sources+=item;}
     if(!rr.census.empty()){
      const bool slow=ms>5.0;bool emit=false;
      if(slow){++slowSeen;emit=slowSeen<=400||slowSeen%5==0;}else emit=(++fastSeen%200)==1;
      if(emit){lines.push_back(std::string("COMPUTE_BATCH ")+(slow?"slow ":"fast ")+head+rr.census+sources+" probe={"+detail+"}");
       for(const auto& g:graphicsContext)lines.push_back(std::string("GPU_BATCH_CONTEXT for=")+std::to_string(rr.serial)+" "+g);}
     }else if(!detail.empty()){
      std::string entry=std::string(head)+"serial="+std::to_string(rr.serial)+sources+" probe={"+detail+"}";
      const double exec=detail.rfind("exec=",0)==0?std::atof(detail.c_str()+5):0.;
      if(exec>=9.0)lines.push_back("GPU_BATCH_LONG "+entry);
      graphicsContext.push_back(std::move(entry));while(graphicsContext.size()>4)graphicsContext.pop_front();
     }
    }}
   for(const auto& line:lines)log(line);}
  if(finished.empty())continue;
  f.reset(f.device,uint32_t(finished.size()),finished.data());
  std::lock_guard<std::mutex> lock(doneMutex);
  for(auto fence:finished){donePending.erase(std::remove_if(donePending.begin(),donePending.end(),[&](auto& p){return p.first==fence;}),donePending.end());doneFree.push_back(fence);}
 }
}
// Returns a fence for a fence-only marker submit, or VK_NULL_HANDLE.
inline VkFence doneFence(const DoneFns& fns){
 if(!on())return VK_NULL_HANDLE;
 std::lock_guard<std::mutex> lock(doneMutex);
 if(doneStopping)return VK_NULL_HANDLE;
 if(!doneFns.device)doneFns=fns;else if(doneFns.device!=fns.device)return VK_NULL_HANDLE;
 if(donePending.size()>=256)return VK_NULL_HANDLE;
 if(!doneThread){try{doneThread=new std::thread(doneWatcher);}catch(const std::system_error&){return VK_NULL_HANDLE;}}
 if(!doneFree.empty()){auto f=doneFree.back();doneFree.pop_back();return f;}
 VkFenceCreateInfo ci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};VkFence f{};
 return fns.create(fns.device,&ci,nullptr,&f)==VK_SUCCESS?f:VK_NULL_HANDLE;
}
// Called after the device is idle. Stop the fence reader before releasing its handles.
inline void doneStop(VkDevice device){
 std::unique_lock<std::mutex> lock(doneMutex);
 if(doneFns.device!=device)return;
 doneStopping=true;doneCv.notify_one();
 std::unique_ptr<std::thread> worker(doneThread);doneThread=nullptr;lock.unlock();
 if(worker)worker->join();
 lock.lock();
 for(auto fence:doneFree)doneFns.destroy(device,fence,nullptr);
 for(const auto& pending:donePending)doneFns.destroy(device,pending.first,nullptr);
 doneFree.clear();donePending.clear();doneReaders.clear();doneFns={};doneStopping=false;
}
inline void doneAttach(uint64_t serial,ProbeReader reader){std::lock_guard<std::mutex> lock(doneMutex);if(!doneStopping)doneReaders[serial]=std::move(reader);}
inline void doneDetach(uint64_t serial){ProbeReader reader;{std::lock_guard<std::mutex> lock(doneMutex);const auto it=doneReaders.find(serial);if(it==doneReaders.end())return;reader=std::move(it->second);doneReaders.erase(it);}reader(false,1e9);}
inline void doneSubmitted(VkFence fence,uint64_t serial,bool ok){
 std::lock_guard<std::mutex> lock(doneMutex);
 if(ok){donePending.emplace_back(fence,serial);doneCv.notify_one();}else doneFree.push_back(fence);
}
inline const SubmitRec* recBySerial(uint64_t s){if(!s)return nullptr;const auto& r=recs[s%1024];return r.serial==s?&r:nullptr;}
inline std::string describeRec(const SubmitRec& r,int64_t ref){
 char text[200]{};snprintf(text,sizeof(text),"%u.%u tid=%lu ageMs=%.2f w/c/s=%u/%u/%u%s by=%s",r.family,r.index,static_cast<unsigned long>(r.tid),double(ref-r.at)/1e6,r.waits,r.cmds,r.signals,r.fenced?" fenced":"",r.caller);
 return text;
}
inline std::string provenance(VkFence fence,int64_t start){
 std::lock_guard<std::mutex> lock(recMutex);
 auto it=fenceRec.find(fence);if(it==fenceRec.end())return " prov=untracked";
 const auto* waited=recBySerial(it->second);if(!waited)return " prov=expired";
 std::string text=" prov={"+describeRec(*waited,start);
 for(unsigned k=0;k<4&&waited->w[k];++k){
  auto sit=signaler.find(waited->w[k]);const auto* a=sit==signaler.end()?nullptr:recBySerial(sit->second);
  text+=" w"+std::to_string(k)+"<-["+(a?describeRec(*a,start):std::string("unknown"));
  if(a)for(unsigned j=0;j<4&&a->w[j];++j){auto s2=signaler.find(a->w[j]);const auto* b=s2==signaler.end()?nullptr:recBySerial(s2->second);
   text+=" w"+std::to_string(j)+"<-("+(b?describeRec(*b,start):std::string("unknown"))+")";}
  text+="]";
 }
 text+="} recent=";
 // Oldest first, everything in the 45 ms before the wait began.
 std::vector<const SubmitRec*> list;
 for(uint64_t s=recSerial;s>0&&recSerial-s<1024;--s){const auto* r=recBySerial(s);if(!r)break;if(start-r->at>45000000LL)break;list.push_back(r);}
 for(auto i=list.rbegin();i!=list.rend();++i){char item[120]{};const auto& r=**i;
  auto d=doneAt.find(r.serial);char done[24]{};if(d==doneAt.end())snprintf(done,sizeof(done),"-");else snprintf(done,sizeof(done),"%.1f",double(start-d->second)/1e6);
  snprintf(item,sizeof(item),"%.1f:%u.%u:%lu:%u/%u/%u:%s:done=%s",double(start-r.at)/1e6,r.family,r.index,static_cast<unsigned long>(r.tid),r.waits,r.cmds,r.signals,r.caller,done);text+=item;
  if(!r.census.empty())text+=":census=["+r.census+"]";text+=";";}
 return text;
}
inline std::string where(void* address){
 HMODULE module{};wchar_t path[MAX_PATH]{};
 if(!address||!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,reinterpret_cast<LPCWSTR>(address),&module)||!module)
  return "?";
 GetModuleFileNameW(module,path,MAX_PATH);
 std::wstring name(path);const auto slash=name.find_last_of(L"\\/");if(slash!=std::wstring::npos)name.erase(0,slash+1);
 std::string narrow;for(auto c:name)narrow+=c<128?char(c):'_';
 char offset[32]{};snprintf(offset,sizeof(offset),"+0x%llx",static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address)-reinterpret_cast<uintptr_t>(module)));
 return narrow+offset;
}
inline void submitted(VkFence fence,uint32_t family,uint32_t waits,uint32_t commands,uint32_t signals,bool acquireWait=false){
 if(!fence||!on())return;
 Submit s{nowNs(),GetCurrentThreadId(),family,waits,commands,signals,++submitSerial,acquireWait};
 std::lock_guard<std::mutex> lock(mutex);fences[fence]=s;
}
inline void acquireBegin(){if(on()){acquireStartNs=nowNs();acquireTid=GetCurrentThreadId();}}
inline void acquireEnd(){
 if(!on())return;const auto end=nowNs();acquireEndNs=end;
 static std::mutex m;static uint64_t count{};static double sum{},max{};static int64_t last{};
 const double span=ms(acquireStartNs.load(),end);
 std::lock_guard<std::mutex> lock(m);sum+=span;if(span>max)max=span;
 if(++count>=120&&end-last>=1000000000LL){log("FRAME_CPU section=acquireWithXrWait samples="+std::to_string(count)+" meanMs="+std::to_string(sum/count)+" maxMs="+std::to_string(max));count=0;sum=max=0;last=end;}
}
inline void present(){
 if(!on())return;const auto now=nowNs();
 static std::mutex m;static uint64_t count{};static double sum{},max{};static int64_t last{};
 const double span=ms(acquireEndNs.load(),now);presentNs=now;presentTid=GetCurrentThreadId();
 std::lock_guard<std::mutex> lock(m);if(span>=0){sum+=span;if(span>max)max=span;}
 if(++count>=120&&now-last>=1000000000LL){log("FRAME_CPU section=acquireToPresent samples="+std::to_string(count)+" meanMs="+std::to_string(sum/count)+" maxMs="+std::to_string(max));count=0;sum=max=0;last=now;}
}
inline void waited(int64_t start,uint32_t count,const VkFence* list,VkBool32 all,uint64_t timeout,VkResult result){
 if(!on())return;const auto end=nowNs();const double waitMs=double(end-start)/1e6;
 if(waitMs<4.)return;
 const auto n=++longWaits;if(n>400&&n%20)return;
 void* stack[10]{};const auto frames=RtlCaptureStackBackTrace(1,10,stack,nullptr);
 std::string text="FENCE_LONG_WAIT n="+std::to_string(n)+" ms="+std::to_string(waitMs)+" tid="+std::to_string(GetCurrentThreadId())+
  " result="+std::to_string(result)+" fences="+std::to_string(count)+" all="+std::to_string(all)+
  " timeoutMs="+(timeout==UINT64_MAX?std::string("inf"):std::to_string(double(timeout)/1e6))+
  " acquireTid="+std::to_string(acquireTid.load())+" presentTid="+std::to_string(presentTid.load())+
  " sinceAcquireStartMs="+std::to_string(ms(acquireStartNs.load(),start))+" sinceAcquireEndMs="+std::to_string(ms(acquireEndNs.load(),start))+
  " sincePresentMs="+std::to_string(ms(presentNs.load(),start));
 {std::lock_guard<std::mutex> lock(mutex);const auto latest=submitSerial.load();
  for(uint32_t i=0;i<count&&i<4;++i){auto it=fences.find(list[i]);
   if(it==fences.end()){text+=" f"+std::to_string(i)+"=untracked";continue;}
   const auto& s=it->second;
   text+=" f"+std::to_string(i)+"={family="+std::to_string(s.family)+" submitTid="+std::to_string(s.tid)+" submitAgeMs="+std::to_string(ms(s.at,start))+
    " submitsSince="+std::to_string(latest-s.serial)+" waits="+std::to_string(s.waits)+" cmds="+std::to_string(s.commands)+" signals="+std::to_string(s.signals)+" acquireSem="+std::to_string(s.acquireWait)+"}";}}
 text+=" stack=";for(USHORT i=0;i<frames;++i){if(i)text+=',';text+=where(stack[i]);}
 if(count)text+=provenance(list[0],start);
 log(text);
}
}
}
