#pragma once
#include "OpenXRRuntimePolicy.h"
#include <exception>
namespace kharvox {
inline bool nativeXrReleaseRuntime(OpenXRRuntimeKind runtime){
 return isSteamBackedOpenXRRuntime(runtime)||runtime==OpenXRRuntimeKind::VirtualDesktop;
}
// ARGENT's owned stereo source always submits its copy on the exact queue
// bound to OpenXR. The same ordering applies to projection and menu quad
// layers; CPU resource reuse still waits for the private fence afterwards.
// SteamVR (and VDXR4Steam) consume on that same session queue, as VDXR does.
inline bool sfsEarlyXrRelease(bool requested,OpenXRRuntimeKind runtime,bool ownedSource,
 bool sessionQueue,bool copyFence,bool queueSynchronized){
 return requested&&nativeXrReleaseRuntime(runtime)&&ownedSource&&sessionQueue&&copyFence&&queueSynchronized;
}
// Once the images are released early, nothing in this present needs the copy
// to have finished. Its fence is then retired by the next user of the copy's
// command buffer/fence/hand framebuffers/borrowed depth instead of blocking the
// game here. The source ring's retire submission must share the copy queue so
// its fence also covers the copy. Frame generation keeps the old schedule.
inline bool sfsDeferredCopyFence(bool early,bool enabled,bool sourceRetireOnCopyQueue,bool framegen){
 return early&&enabled&&sourceRetireOnCopyQueue&&!framegen;
}
// One in-flight XR copy. drain() is a no-op unless a copy is pending. retire()
// always runs once a pending copy is drained, told whether wait() failed, and
// a wait failure is then rethrown. The record is cleared before wait() so a
// re-entrant drain cannot retire twice.
class DeferredCopyCompletion {
 bool pending_{};
public:
 bool pending()const{return pending_;}
 void defer(){pending_=true;}
 template<class Wait,class Retire> void drain(Wait wait,Retire retire){
  if(!pending_)return;
  pending_=false;
  std::exception_ptr failure;
  try{wait();}catch(...){failure=std::current_exception();}
  retire(failure!=nullptr);
  if(failure)std::rethrow_exception(failure);
 }
};

// Called after a successful copy submission. publish() releases the XR images
// and ends the frame. Neither schedule can return to the next frame before
// wait() succeeds. Exceptions propagate to the caller's GPU retirement path.
template<class Wait,class Publish>
void finishSfsXrSubmission(bool early,Wait wait,Publish publish){
 if(!early)wait();
 publish();
 if(early)wait();
}
inline bool nativeEarlyXrRelease(bool requested,OpenXRRuntimeKind runtime,bool nativePair,bool projection,
 bool copyFence,bool queueSynchronized,bool readback){
 return requested&&nativeXrReleaseRuntime(runtime)&&nativePair&&projection&&copyFence&&queueSynchronized&&!readback;
}
inline bool nativeXrCopyFenceRequested(OpenXRRuntimeKind runtime,bool requested,bool nativePair,
 bool projection,bool queueSynchronized,bool readback){
 // Steam already used a private copy fence before this experiment. VDXR's
 // baseline/readback/loading paths retain queue-idle completion.
 return isSteamBackedOpenXRRuntime(runtime)
     ||nativeEarlyXrRelease(requested,runtime,nativePair,projection,true,queueSynchronized,readback);
}
// Image ownership may pass to the runtime after queue submission. CPU readers
// and application resources still require a verified completion before reuse.
class NativeXrCopyLifetime {
 bool early_{},submitted_{},completed_{};
public:
 explicit NativeXrCopyLifetime(bool early):early_(early){}
 void submitted(bool success){submitted_=success;}
 void completed(bool success){completed_=submitted_&&success;}
 bool canReleaseImages()const{return submitted_&&(early_||completed_);}
 bool canRetireResources()const{return submitted_&&completed_;}
};
}
