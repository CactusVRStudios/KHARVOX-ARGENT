#pragma once
// Eye gaze shared between the OpenXR thread (publisher) and the Vulkan
// recording threads (gaze-following variable rate shading, sfs/GazeVrs.h).
// Ported from the BO3 VR foveation work (core/stereo/foveation, xr/eye_gaze):
// XR_EXT_eye_gaze_interaction pose, projected through each eye's own pose and
// asymmetric FOV. VRS keeps no history, so the newest gaze is used unsmoothed.
// Without a valid gaze the head's forward axis is projected the same way, so
// "fixed" foveation sits on each eye's straight-ahead, not the image middle.
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <openxr/openxr.h>

namespace argent::gaze {
struct Eye { float gx{},gy{};            // gaze direction as tangents in this eye's frame (x right, y up)
             float l{-1},r{1},d{-1},u{1}; }; // the eye's FOV tangents
struct Snapshot { bool valid{};bool tracked{};uint64_t serial{};Eye eye[2]; };

inline std::mutex& lock(){static std::mutex m;return m;}
inline Snapshot& shared(){static Snapshot s;return s;}

// ARGENT_VRS=0 turns the whole feature (extension, pipelines, binds) off.
inline bool vrsRequested(){static const bool on=[]{const char* v=std::getenv("ARGENT_VRS");return !(v&&v[0]=='0'&&!v[1]);}();return on;}
// ARGENT_VRS_GAZE=0: fixed foveation (head forward) even with an eye tracker.
inline bool gazeRequested(){static const bool on=[]{const char* v=std::getenv("ARGENT_VRS_GAZE");return !(v&&v[0]=='0'&&!v[1]);}();return on;}

// Rotate v by the inverse of unit quaternion q.
inline XrVector3f inverseRotate(const XrQuaternionf& q,const XrVector3f& v){
 const float x=-q.x,y=-q.y,z=-q.z,w=q.w;
 const float tx=2*(y*v.z-z*v.y),ty=2*(z*v.x-x*v.z),tz=2*(x*v.y-y*v.x);
 return {v.x+w*tx+(y*tz-z*ty),v.y+w*ty+(z*tx-x*tz),v.z+w*tz+(x*ty-y*tx)};
}
inline XrVector3f forward(const XrQuaternionf& q){
 return {-2*(q.x*q.z+q.w*q.y),-2*(q.y*q.z-q.w*q.x),-(1-2*(q.x*q.x+q.y*q.y))};
}
// direction: the gaze (or the head's forward) in the views' space.
inline void publish(const XrView* views,const XrVector3f& direction,bool tracked){
 Snapshot next{};next.tracked=tracked;next.valid=true;
 for(int i=0;i<2;++i){
  const auto d=inverseRotate(views[i].pose.orientation,direction);
  if(!(d.z<-1e-3f)){next.valid=false;break;}
  auto& e=next.eye[i];e.gx=d.x/-d.z;e.gy=d.y/-d.z;
  const auto& f=views[i].fov;e.l=std::tan(f.angleLeft);e.r=std::tan(f.angleRight);e.d=std::tan(f.angleDown);e.u=std::tan(f.angleUp);
  if(!(e.r>e.l&&e.u>e.d)){next.valid=false;break;}
 }
 std::lock_guard<std::mutex> g(lock());next.serial=shared().serial+1;shared()=next;
}
inline Snapshot read(){std::lock_guard<std::mutex> g(lock());return shared();}
}
