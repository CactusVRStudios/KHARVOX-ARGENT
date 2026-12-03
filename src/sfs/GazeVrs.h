#pragma once
// Gaze-following variable rate shading for the stereo scene passes, ported
// from the BO3 VR foveation (core/stereo/foveation + game/bo3/vrs_draw):
// rings in degrees from the gaze (full rate inside 14 deg, 2x2 to 26 deg, 2x4
// beyond), measured as the true angle between each tile's centre and the gaze
// through each eye's own asymmetric FOV. BO3 used NVAPI's D3D11 VRS; this is
// the same hardware path in Vulkan (VK_NV_shading_rate_image).
//
// Shape:
//  - Only the stereo pipeline variants of render-pass subpasses with a depth
//    attachment and a colour target get the shading-rate state (the scene
//    passes; post/UI/blits have no depth and are never touched).
//  - Both eyes render into one multiview framebuffer at the same pixel
//    coordinates, so one rate image serves both: each tile takes the finer
//    rate of the two eyes' patterns (never coarser than either eye wants).
//  - Patterns are built on a worker thread (never on the game's frame path)
//    into a host staging buffer, uploaded with the layer's own submission,
//    and a slot becomes current only after its upload fence has signalled. A
//    pass therefore never binds an image that is not fully written.
//  - Passes whose size has no pattern (or before the first one) bind an
//    all-1x1 image, so every enabled pipeline always has a valid image bound.
// Off: ARGENT_VRS=0. Fixed (head-forward) foveation: ARGENT_VRS_GAZE=0.
// Ring sizes: ARGENT_VRS_INNER / ARGENT_VRS_MIDDLE (degrees).
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "../GazeShared.h"

namespace argent::sfs {
class GazeVrs {
public:
 static constexpr uint32_t kSlots=6,kExtents=4,kDim=256;
 using Log=void(*)(const std::string&);

 static GazeVrs& instance(){static auto* v=new GazeVrs;return *v;}
 bool ready()const{return ready_.load(std::memory_order_acquire);}

 // Synchronous setup at device creation (no other user of the queue yet).
 bool init(VkDevice d,PFN_vkGetDeviceProcAddr gdpa,PFN_vkSetDeviceLoaderData setData,const VkPhysicalDeviceMemoryProperties& memory,
           VkExtent2D texel,uint32_t family,std::recursive_mutex* queueMutex,Log log){
  if(device_)return false;
  log_=log;device_=d;gdpa_=gdpa;texel_=texel;family_=family;queueMutex_=queueMutex;
  if(!texel.width||!texel.height){note("VRS_DISABLED texel size 0");return false;}
  inner_=degrees("ARGENT_VRS_INNER",14.f);middle_=std::max(inner_+1.f,degrees("ARGENT_VRS_MIDDLE",26.f));
  {const float step=degrees("ARGENT_VRS_STEP",2.f);const float c=std::cos(step*3.14159265f/180.f);cosStep2_=c*c;}
  try{
   load();
   reinterpret_cast<PFN_vkGetDeviceQueue>(gdpa(d,"vkGetDeviceQueue"))(d,family,0,&queue_);
   if(!queue_)throw std::runtime_error("no queue");if(setData&&setData(d,queue_)!=VK_SUCCESS)throw std::runtime_error("queue loader data");
   VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};pi.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;pi.queueFamilyIndex=family;
   ok(vk.createCommandPool(d,&pi,nullptr,&pool_),"pool");
   VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};ai.commandPool=pool_;ai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;ai.commandBufferCount=kSlots+1;
   std::array<VkCommandBuffer,kSlots+1> cbs{};ok(vk.allocateCommandBuffers(d,&ai,cbs.data()),"command buffers");
   for(auto cb:cbs)if(setData)ok(setData(d,cb),"command loader data");
   // kSlots pattern images (kExtents layers each) + one flat image.
   for(uint32_t i=0;i<=kSlots;++i){auto& s=slots_[i];s.cb=cbs[i];
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};ii.imageType=VK_IMAGE_TYPE_2D;ii.format=VK_FORMAT_R8_UINT;ii.extent={kDim,kDim,1};ii.mipLevels=1;ii.arrayLayers=kExtents;
    ii.samples=VK_SAMPLE_COUNT_1_BIT;ii.tiling=VK_IMAGE_TILING_OPTIMAL;ii.usage=VK_IMAGE_USAGE_SHADING_RATE_IMAGE_BIT_NV|VK_IMAGE_USAGE_TRANSFER_DST_BIT;ii.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;
    ok(vk.createImage(d,&ii,nullptr,&s.image),"image");
    VkMemoryRequirements r{};vk.getImageMemoryRequirements(d,s.image,&r);
    s.imageMemory=allocate(memory,r,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,0);ok(vk.bindImageMemory(d,s.image,s.imageMemory,0),"bind image");
    for(uint32_t e=0;e<kExtents;++e){VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};vi.image=s.image;vi.viewType=VK_IMAGE_VIEW_TYPE_2D;vi.format=VK_FORMAT_R8_UINT;
     vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,e,1};ok(vk.createImageView(d,&vi,nullptr,&s.views[e]),"view");}
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};bi.size=VkDeviceSize(kExtents)*kDim*kDim;bi.usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    ok(vk.createBuffer(d,&bi,nullptr,&s.staging),"staging");vk.getBufferMemoryRequirements(d,s.staging,&r);
    s.stagingMemory=allocate(memory,r,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,0);ok(vk.bindBufferMemory(d,s.staging,s.stagingMemory,0),"bind staging");
    ok(vk.mapMemory(d,s.stagingMemory,0,bi.size,0,&s.mapped),"map");std::memset(s.mapped,0,size_t(bi.size));
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};ok(vk.createFence(d,&fi,nullptr,&s.fence),"fence");
   }
   // Every image to all-zero (palette entry 0 = 1x1), waited here once.
   {std::lock_guard<std::recursive_mutex> lock(*queueMutex_);
    for(uint32_t i=0;i<=kSlots;++i)submit(i);
    std::array<VkFence,kSlots+1> fences{};for(uint32_t i=0;i<=kSlots;++i)fences[i]=slots_[i].fence;
    ok(vk.waitForFences(d,kSlots+1,fences.data(),VK_TRUE,5000000000ull),"initial upload");}
   for(auto& s:slots_)s.submitted=false;
   ready_.store(true,std::memory_order_release);
   worker_=std::thread([this]{run();});
   note("VRS_READY texel="+std::to_string(texel.width)+"x"+std::to_string(texel.height)+" innerDeg="+std::to_string(inner_)+" middleDeg="+std::to_string(middle_)+" rates=1x1/2x2/2x4 gaze="+std::to_string(gaze::gazeRequested()));
   return true;
  }catch(const std::exception& e){note(std::string("VRS_DISABLED ")+e.what());ready_.store(false);return false;}
 }
 void stopWorker(VkDevice d){
  if(device_!=d)return;
  ready_.store(false);
  {std::lock_guard<std::mutex> l(workMutex_);stop_=true;}wake_.notify_all();if(worker_.joinable())worker_.join();
 }
 void releaseIdle(VkDevice d){
  if(device_!=d)return;
  for(auto& s:slots_){if(s.fence)vk.destroyFence(device_,s.fence,nullptr);for(auto v:s.views)if(v)vk.destroyImageView(device_,v,nullptr);if(s.image)vk.destroyImage(device_,s.image,nullptr);
   if(s.staging)vk.destroyBuffer(device_,s.staging,nullptr);if(s.imageMemory)vk.freeMemory(device_,s.imageMemory,nullptr);if(s.stagingMemory)vk.freeMemory(device_,s.stagingMemory,nullptr);s={};}
  if(pool_)vk.destroyCommandPool(device_,pool_,nullptr);pool_=VK_NULL_HANDLE;device_=VK_NULL_HANDLE;
  current_=-1;pending_=-1;next_=0;lastExtentCount_=~0u;extentCount_=0;dlssOutput_={};dlssInput_={};
  dirty_=stop_=contentChanged_=deferred_=lastBuilt_=lastDlssLive_=false;lastTracked_=-1;menu_=false;lastContentMs_=-1000000;
 }
 // The OpenXR thread published a new gaze: let the worker rebuild if needed.
 void gazeChanged(){if(!ready())return;{std::lock_guard<std::mutex> l(workMutex_);dirty_=true;}wake_.notify_one();}

 // Pipeline state chained into the stereo variant's viewport state.
 struct PipelineChain {VkPipelineViewportStateCreateInfo viewport{};VkPipelineViewportShadingRateImageStateCreateInfoNV rate{};std::vector<VkShadingRatePaletteNV> palettes;};
 static constexpr VkShadingRatePaletteEntryNV kEntries[3]={VK_SHADING_RATE_PALETTE_ENTRY_1_INVOCATION_PER_PIXEL_NV,VK_SHADING_RATE_PALETTE_ENTRY_1_INVOCATION_PER_2X2_PIXELS_NV,VK_SHADING_RATE_PALETTE_ENTRY_1_INVOCATION_PER_2X4_PIXELS_NV};
 bool apply(VkGraphicsPipelineCreateInfo& info,PipelineChain& chain)const{
  if(!ready()||!info.pViewportState||!info.pViewportState->viewportCount)return false;
  if(info.pRasterizationState&&info.pRasterizationState->rasterizerDiscardEnable)return false;
  bool fragment=false;for(uint32_t k=0;k<info.stageCount;++k)fragment|=info.pStages[k].stage==VK_SHADER_STAGE_FRAGMENT_BIT;if(!fragment)return false;
  if(info.pDynamicState)for(uint32_t k=0;k<info.pDynamicState->dynamicStateCount;++k){const auto ds=info.pDynamicState->pDynamicStates[k];
   if(ds==VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT||ds==VK_DYNAMIC_STATE_VIEWPORT_SHADING_RATE_PALETTE_NV||ds==VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT)return false;}
  for(auto n=static_cast<const VkBaseInStructure*>(info.pViewportState->pNext);n;n=n->pNext)if(n->sType==VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_SHADING_RATE_IMAGE_STATE_CREATE_INFO_NV)return false;
  chain.viewport=*info.pViewportState;chain.palettes.assign(chain.viewport.viewportCount,VkShadingRatePaletteNV{3,kEntries});
  chain.rate={VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_SHADING_RATE_IMAGE_STATE_CREATE_INFO_NV};chain.rate.pNext=chain.viewport.pNext;chain.rate.shadingRateImageEnable=VK_TRUE;
  chain.rate.viewportCount=chain.viewport.viewportCount;chain.rate.pShadingRatePalettes=chain.palettes.data();
  chain.viewport.pNext=&chain.rate;info.pViewportState=&chain.viewport;return true;
 }
 // DLSS renders its input into the top-left of output-sized targets: passes of
 // the output's size hold the eye's view in input x input pixels, not the
 // whole target. Called per evaluation; cheap when unchanged.
 void content(VkExtent2D output,VkExtent2D input){
  if(!ready()||!input.width||!input.height||input.width>output.width||input.height>output.height)return;
  lastContentMs_.store(nowMs(),std::memory_order_relaxed);
  bool changed=false;{std::lock_guard<std::mutex> l(extentMutex_);
   if(dlssOutput_.width==output.width&&dlssOutput_.height==output.height&&dlssInput_.width==input.width&&dlssInput_.height==input.height)return;
   dlssOutput_=output;dlssInput_=input;
   for(uint32_t i=0;i<extentCount_;++i){const auto c=(extents_[i].width==output.width&&extents_[i].height==output.height)?input:extents_[i];
    if(c.width!=content_[i].width||c.height!=content_[i].height){content_[i]=c;changed=true;}}}
  if(changed){{std::lock_guard<std::mutex> w(workMutex_);dirty_=true;contentChanged_=true;}wake_.notify_one();}
 }
 // A stereo scene pass begins: bind its pattern (or the flat image).
 // Menu / quad view: the whole frame is UI, so everything shades at full rate.
 void menu(bool quad){menu_.store(quad,std::memory_order_relaxed);}
 void bind(VkCommandBuffer cb,const VkRect2D& area){
  if(!ready())return;
  VkImageView view=slots_[kSlots].views[0];
  if(!menu_.load(std::memory_order_relaxed)&&area.offset.x==0&&area.offset.y==0&&area.extent.width&&area.extent.height){
   const int e=extentIndex(area.extent);const int current=current_.load(std::memory_order_acquire);
   if(e>=0&&current>=0)view=slots_[current].views[e];
  }
  vk.cmdBindShadingRateImage(cb,view,VK_IMAGE_LAYOUT_SHADING_RATE_OPTIMAL_NV);
 }
private:
 struct Slot {VkImage image{};VkDeviceMemory imageMemory{};std::array<VkImageView,kExtents> views{};VkBuffer staging{};VkDeviceMemory stagingMemory{};void* mapped{};VkCommandBuffer cb{};VkFence fence{};bool submitted{};};
 struct Vk {
  PFN_vkCreateCommandPool createCommandPool{};PFN_vkDestroyCommandPool destroyCommandPool{};PFN_vkAllocateCommandBuffers allocateCommandBuffers{};
  PFN_vkCreateImage createImage{};PFN_vkDestroyImage destroyImage{};PFN_vkGetImageMemoryRequirements getImageMemoryRequirements{};PFN_vkBindImageMemory bindImageMemory{};
  PFN_vkCreateImageView createImageView{};PFN_vkDestroyImageView destroyImageView{};PFN_vkCreateBuffer createBuffer{};PFN_vkDestroyBuffer destroyBuffer{};
  PFN_vkGetBufferMemoryRequirements getBufferMemoryRequirements{};PFN_vkBindBufferMemory bindBufferMemory{};PFN_vkAllocateMemory allocateMemory{};PFN_vkFreeMemory freeMemory{};PFN_vkMapMemory mapMemory{};
  PFN_vkCreateFence createFence{};PFN_vkDestroyFence destroyFence{};PFN_vkWaitForFences waitForFences{};PFN_vkGetFenceStatus getFenceStatus{};PFN_vkResetFences resetFences{};
  PFN_vkResetCommandBuffer resetCommandBuffer{};PFN_vkBeginCommandBuffer beginCommandBuffer{};PFN_vkEndCommandBuffer endCommandBuffer{};
  PFN_vkCmdPipelineBarrier cmdPipelineBarrier{};PFN_vkCmdCopyBufferToImage cmdCopyBufferToImage{};PFN_vkQueueSubmit queueSubmit{};PFN_vkCmdBindShadingRateImageNV cmdBindShadingRateImage{};
 } vk;
 std::atomic<bool> ready_{};std::atomic<int> current_{-1};
 VkDevice device_{};PFN_vkGetDeviceProcAddr gdpa_{};VkExtent2D texel_{};uint32_t family_{};std::recursive_mutex* queueMutex_{};VkQueue queue_{};VkCommandPool pool_{};
 std::array<Slot,kSlots+1> slots_{};float inner_{14},middle_{26};Log log_{};
 std::mutex extentMutex_;std::array<VkExtent2D,kExtents> extents_{},content_{};uint32_t extentCount_{};VkExtent2D dlssOutput_{},dlssInput_{};
 std::thread worker_;std::mutex workMutex_;std::condition_variable wake_;bool dirty_{},stop_{};
 int pending_{-1};int next_{0};uint32_t lastExtentCount_{~0u};
 std::atomic<bool> menu_{};bool contentChanged_{};bool deferred_{}; // worker thread only
 std::atomic<int64_t> lastContentMs_{-1000000};bool lastDlssLive_{};int lastTracked_{-1};
 static int64_t nowMs(){return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
 // Rebuild hysteresis (ARGENT_VRS_STEP degrees, default 2) and the last built gaze.
 float cosStep2_{};float lastGaze_[2][2]{};bool lastBuilt_{};std::chrono::steady_clock::time_point lastBuild_{};

 void note(const std::string& s){if(log_)log_(s);}
 static float degrees(const char* name,float fallback){const char* v=std::getenv(name);if(!v)return fallback;const float f=float(std::atof(v));return f>0&&f<=90?f:fallback;}
 static void ok(VkResult r,const char* what){if(r!=VK_SUCCESS)throw std::runtime_error(std::string(what)+" result="+std::to_string(r));}
 template<class T>void get(T& out,const char* name){out=reinterpret_cast<T>(gdpa_(device_,name));if(!out)throw std::runtime_error(std::string("missing ")+name);}
 void load(){
  get(vk.createCommandPool,"vkCreateCommandPool");get(vk.destroyCommandPool,"vkDestroyCommandPool");get(vk.allocateCommandBuffers,"vkAllocateCommandBuffers");
  get(vk.createImage,"vkCreateImage");get(vk.destroyImage,"vkDestroyImage");get(vk.getImageMemoryRequirements,"vkGetImageMemoryRequirements");get(vk.bindImageMemory,"vkBindImageMemory");
  get(vk.createImageView,"vkCreateImageView");get(vk.destroyImageView,"vkDestroyImageView");get(vk.createBuffer,"vkCreateBuffer");get(vk.destroyBuffer,"vkDestroyBuffer");
  get(vk.getBufferMemoryRequirements,"vkGetBufferMemoryRequirements");get(vk.bindBufferMemory,"vkBindBufferMemory");get(vk.allocateMemory,"vkAllocateMemory");get(vk.freeMemory,"vkFreeMemory");get(vk.mapMemory,"vkMapMemory");
  get(vk.createFence,"vkCreateFence");get(vk.destroyFence,"vkDestroyFence");get(vk.waitForFences,"vkWaitForFences");get(vk.getFenceStatus,"vkGetFenceStatus");get(vk.resetFences,"vkResetFences");
  get(vk.resetCommandBuffer,"vkResetCommandBuffer");get(vk.beginCommandBuffer,"vkBeginCommandBuffer");get(vk.endCommandBuffer,"vkEndCommandBuffer");
  get(vk.cmdPipelineBarrier,"vkCmdPipelineBarrier");get(vk.cmdCopyBufferToImage,"vkCmdCopyBufferToImage");get(vk.queueSubmit,"vkQueueSubmit");get(vk.cmdBindShadingRateImage,"vkCmdBindShadingRateImageNV");
 }
 VkDeviceMemory allocate(const VkPhysicalDeviceMemoryProperties& m,const VkMemoryRequirements& r,VkMemoryPropertyFlags want,int){
  for(uint32_t j=0;j<m.memoryTypeCount;++j)if((r.memoryTypeBits&(1u<<j))&&(m.memoryTypes[j].propertyFlags&want)==want){
   VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ai.allocationSize=r.size;ai.memoryTypeIndex=j;VkDeviceMemory out{};ok(vk.allocateMemory(device_,&ai,nullptr,&out),"allocate");return out;}
  throw std::runtime_error("no memory type");
 }
 // Caller holds the queue mutex.
 void submit(uint32_t i){
  auto& s=slots_[i];ok(vk.resetCommandBuffer(s.cb,0),"reset");VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;ok(vk.beginCommandBuffer(s.cb,&bi),"begin");
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;b.image=s.image;b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,kExtents};
  b.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;b.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;b.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
  vk.cmdPipelineBarrier(s.cb,VK_PIPELINE_STAGE_SHADING_RATE_IMAGE_BIT_NV|VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&b);
  VkBufferImageCopy c{};c.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,kExtents};c.imageExtent={kDim,kDim,1};
  vk.cmdCopyBufferToImage(s.cb,s.staging,s.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&c);
  b.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;b.newLayout=VK_IMAGE_LAYOUT_SHADING_RATE_OPTIMAL_NV;b.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;b.dstAccessMask=VK_ACCESS_SHADING_RATE_IMAGE_READ_BIT_NV;
  vk.cmdPipelineBarrier(s.cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_SHADING_RATE_IMAGE_BIT_NV,0,0,nullptr,0,nullptr,1,&b);
  ok(vk.endCommandBuffer(s.cb),"end");ok(vk.resetFences(device_,1,&s.fence),"reset fence");
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};si.commandBufferCount=1;si.pCommandBuffers=&s.cb;ok(vk.queueSubmit(queue_,1,&si,s.fence),"submit");s.submitted=true;
 }
 int extentIndex(VkExtent2D e){
  std::lock_guard<std::mutex> l(extentMutex_);
  for(uint32_t i=0;i<extentCount_;++i)if(extents_[i].width==e.width&&extents_[i].height==e.height)return int(i);
  if(extentCount_>=kExtents||(e.width+texel_.width-1)/texel_.width>kDim||(e.height+texel_.height-1)/texel_.height>kDim)return -1;
  extents_[extentCount_]=e;content_[extentCount_]=(dlssOutput_.width==e.width&&dlssOutput_.height==e.height&&dlssInput_.width)?dlssInput_:e;const int index=int(extentCount_++);
  {std::lock_guard<std::mutex> w(workMutex_);dirty_=true;}wake_.notify_one();
  return index; // that layer is all-1x1 in the current slot until the worker's next upload
 }
 void run(){
  for(;;){
   {std::unique_lock<std::mutex> l(workMutex_);wake_.wait_for(l,std::chrono::milliseconds(pending_>=0||deferred_?2:50),[&]{return stop_||dirty_;});if(stop_)return;dirty_=false;}
   deferred_=false; // a deferred rebuild retries on this timed pass, never by spinning on dirty_
   try{step();}catch(const std::exception& e){note(std::string("VRS_UPLOAD_FAILED ")+e.what());return;} // images stay valid; the pattern just stops following
  }
 }
 void step(){
  if(pending_>=0){
   if(vk.getFenceStatus(device_,slots_[pending_].fence)!=VK_SUCCESS)return;
   current_.store(pending_,std::memory_order_release);pending_=-1;
  }
  const auto g=gaze::read();if(!g.valid)return;
  std::array<VkExtent2D,kExtents> extents{},contents{};uint32_t count{};{std::lock_guard<std::mutex> l(extentMutex_);extents=extents_;contents=content_;count=extentCount_;}
  bool forced=false;{std::lock_guard<std::mutex> w(workMutex_);forced=contentChanged_;contentChanged_=false;}
  if(!count)return;
  // DLSS content mapping only while DLSS is actually evaluating. Turning DLSS
  // off in game stops content() calls: the whole target is the image again.
  const bool dlssLive=nowMs()-lastContentMs_.load(std::memory_order_relaxed)<300;
  if(dlssLive!=lastDlssLive_){lastDlssLive_=dlssLive;forced=true;note(std::string("VRS_CONTENT dlss=")+(dlssLive?"1":"0"));}
  if(!dlssLive)contents=extents;
  if(int(g.tracked)!=lastTracked_){lastTracked_=g.tracked;note(std::string("VRS_GAZE tracked=")+(g.tracked?"1":"0"));}
  // Rebuild only when the gaze moved more than step_ degrees in either eye
  // since the last built pattern (eye-tracker jitter crossed a 16 px tile on
  // nearly every sample: ~240 rebuilds+uploads a second), and at most once per
  // display frame. Extent/content changes always rebuild.
  const bool structural=forced||count!=lastExtentCount_;
  if(!structural&&lastBuilt_){
   bool moved=false;
   for(int e=0;e<2&&!moved;++e){const auto& v=g.eye[e];const auto& p=lastGaze_[e];
    const float dot=v.gx*p[0]+v.gy*p[1]+1.f,a=v.gx*v.gx+v.gy*v.gy+1.f,b=p[0]*p[0]+p[1]*p[1]+1.f;
    moved=dot<=0.f||dot*dot<cosStep2_*a*b;}
   if(!moved)return;
  }
  const auto now=std::chrono::steady_clock::now();
  if(!structural&&lastBuilt_&&now-lastBuild_<std::chrono::microseconds(10500)){deferred_=true;return;}
  // Next slot: never the current one, and its previous upload must be done.
  int slot=next_;for(int tries=0;tries<int(kSlots);++tries){slot=(next_+tries)%int(kSlots);if(slot!=current_.load())break;}
  auto& s=slots_[slot];if(s.submitted&&vk.getFenceStatus(device_,s.fence)!=VK_SUCCESS){
   if(forced){std::lock_guard<std::mutex> w(workMutex_);contentChanged_=true;} // keep the forced rebuild for the retry
   deferred_=true;return;}
  const float ci=std::cos(inner_*3.14159265f/180.f),cm=std::cos(middle_*3.14159265f/180.f);
  const float ci2=ci*ci,cm2=cm*cm;
  auto* out=static_cast<uint8_t*>(s.mapped);
  std::array<float,kDim> colT{};
  for(uint32_t e=0;e<kExtents;++e){uint8_t* layer=out+size_t(e)*kDim*kDim;
   if(e>=count){std::memset(layer,0,size_t(kDim)*kDim);continue;}
   const auto f=extents[e],x=contents[e];
   // Same extent and content as an earlier layer: same pattern.
   bool copied=false;
   for(uint32_t k=0;k<e&&!copied;++k)if(extents[k].width==f.width&&extents[k].height==f.height&&contents[k].width==x.width&&contents[k].height==x.height){
    std::memcpy(layer,out+size_t(k)*kDim*kDim,size_t(kDim)*kDim);copied=true;}
   if(copied)continue;
   const uint32_t tw=std::min(kDim,(f.width+texel_.width-1)/texel_.width),th=std::min(kDim,(f.height+texel_.height-1)/texel_.height);
   std::memset(layer,2,size_t(kDim)*kDim);
   for(int eye=0;eye<2;++eye){const auto& v=g.eye[eye];const float gn2=1.f/(v.gx*v.gx+v.gy*v.gy+1.f);
    // Tiles past the content (DLSS's unused target area) keep the outer rate:
    // nothing visible is drawn there. A tile straddling the edge counts as inside.
    uint32_t cols=0;
    for(;cols<tw;++cols){if(cols*texel_.width>=x.width)break;const float px=std::min(1.f,(cols+.5f)*texel_.width/float(x.width));colT[cols]=v.l+px*(v.r-v.l);}
    for(uint32_t ty=0;ty<th;++ty){if(ty*texel_.height>=x.height)break;const float py=std::min(1.f,(ty+.5f)*texel_.height/float(x.height));const float ty_=v.u-py*(v.u-v.d);uint8_t* row=layer+size_t(ty)*kDim;
     const float yDot=ty_*v.gy+1.f,yLen=ty_*ty_+1.f;
     for(uint32_t tx=0;tx<cols;++tx){const float tx_=colT[tx];
      // cos(angle)^2 = dot^2/(|tile|^2 |gaze|^2), compared without square roots.
      const float dot=tx_*v.gx+yDot;if(dot<=0.f)continue;
      const float c2=dot*dot*gn2/(tx_*tx_+yLen);
      const uint8_t rate=c2>=ci2?0:c2>=cm2?1:2;if(rate<row[tx])row[tx]=rate;}}
   }
  }
  {std::lock_guard<std::recursive_mutex> lock(*queueMutex_);submit(uint32_t(slot));}
  pending_=slot;next_=(slot+1)%int(kSlots);lastExtentCount_=count;
  for(int e=0;e<2;++e){lastGaze_[e][0]=g.eye[e].gx;lastGaze_[e][1]=g.eye[e].gy;}
  lastBuilt_=true;lastBuild_=now;
  static std::atomic<uint32_t> logged{};if(logged.fetch_add(1)<2)note("VRS_PATTERN extents="+std::to_string(count)+" first="+std::to_string(extents[0].width)+"x"+std::to_string(extents[0].height)+" tracked="+std::to_string(g.tracked));
 }
};
}
