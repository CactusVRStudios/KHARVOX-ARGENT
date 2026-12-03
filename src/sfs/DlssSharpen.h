#pragma once
// [Dlss] Sharpen, ported from the BO3 VR mod (game/bo3/dlss.cpp finish pass):
// AMD FidelityFX CAS, its 3x3 sharpen-only form, on each eye's DLSS output
// right after evaluation. Strongest on soft detail, gentle on edges that are
// already hard, so it restores what reconstruction softened without halos.
// Float (HDR) outputs are carried into 0..1 by x/(1+x) and back after, so a
// bright pixel is never clipped. ARGENT_DLSS_SHARPEN=0..100 (default 50; 0 off).
//
// Recording: copy the eye's output layer into a private image, CAS from that
// into the output (the output's own storage view, the one DLSS wrote), with
// full barriers on both sides. Output is assumed GENERAL (NGX's Vulkan contract
// for its UAV output). An unsupported format is skipped, never guessed.
#include <vulkan/vulkan.h>
#include <array>
#include <algorithm>
#include <iterator>
#include <vector>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include "ShaderCompiler.h"
#include "../EternalDlssAbi.h"

namespace argent::sfs {
class DlssSharpen {
public:
 using Log=void(*)(const std::string&);
 bool ready() const { return ready_; }
 static float strength(){static const float s=[]{const char* v=std::getenv("ARGENT_DLSS_SHARPEN");if(!v)return .5f;const int n=std::atoi(v);return n<=0?0.f:n>=100?1.f:n*.01f;}();return s;}
 void init(VkDevice d,PFN_vkGetDeviceProcAddr gdpa,const VkPhysicalDeviceMemoryProperties& memory,Log log){
  device_=d;gdpa_=gdpa;memory_=memory;log_=log;
  if(strength()<=0){note("DLSS_SHARPEN off");return;}
  try{load();
   VkDescriptorSetLayoutBinding b[2]{{0,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr},{1,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr}};
   VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};li.flags=VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;li.bindingCount=2;li.pBindings=b;ok(vk.createDescriptorSetLayout(d,&li,nullptr,&setLayout_),"set layout");
   VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT,0,16};
   VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};pi.setLayoutCount=1;pi.pSetLayouts=&setLayout_;pi.pushConstantRangeCount=1;pi.pPushConstantRanges=&pr;ok(vk.createPipelineLayout(d,&pi,nullptr,&layout_),"pipeline layout");
   ready_=true;note("DLSS_SHARPEN ready cas=3x3 strength="+std::to_string(strength()));
  }catch(const std::exception& e){note(std::string("DLSS_SHARPEN disabled: ")+e.what());}
 }
 // The owner waits for device idle before releasing recorded resources.
 void shutdown(){
  for(auto& eye:temps_)for(auto& t:eye){
   if(t.view)vk.destroyImageView(device_,t.view,nullptr);
   if(t.image)vk.destroyImage(device_,t.image,nullptr);
   if(t.memory)vk.freeMemory(device_,t.memory,nullptr);
  }
  for(auto& entry:pipelines_)vk.destroyPipeline(device_,entry.second,nullptr);
  if(layout_)vk.destroyPipelineLayout(device_,layout_,nullptr);
  if(setLayout_)vk.destroyDescriptorSetLayout(device_,setLayout_,nullptr);
 }
 // Called with the DLSS pair lock held (one recorder at a time).
 void record(VkCommandBuffer cb,const dlss::Resource& out,int eye){
  if(!ready_||!out.image||!out.view||!out.width||!out.height||eye<0||eye>1)return;
  try{
   const char* qualifier=formatQualifier(out.format);if(!qualifier){skip(out.format);return;}
   auto pipeline=pipelineFor(out.format,qualifier);if(!pipeline)return;
   auto& imagesForEye=temps_[eye];
   auto found=std::find_if(imagesForEye.begin(),imagesForEye.end(),[&](const Temp& t){
    return t.format==out.format&&t.width>=out.width&&t.height>=out.height;
   });
   if(found==imagesForEye.end()){imagesForEye.emplace_back();found=std::prev(imagesForEye.end());createTemp(*found,out);}
   auto& t=*found;
   VkDescriptorImageInfo images[2]{{VK_NULL_HANDLE,t.view,VK_IMAGE_LAYOUT_GENERAL},{VK_NULL_HANDLE,out.view,VK_IMAGE_LAYOUT_GENERAL}};
   VkWriteDescriptorSet w[2]{};for(int k=0;k<2;++k){w[k].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;w[k].dstBinding=uint32_t(k);w[k].descriptorCount=1;w[k].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;w[k].pImageInfo=&images[k];}

   const VkImageSubresourceRange outRange{VK_IMAGE_ASPECT_COLOR_BIT,out.range.baseMipLevel,1,out.range.baseArrayLayer,1};
   VkImageMemoryBarrier b[2]{};for(auto& x:b){x.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;x.srcQueueFamilyIndex=x.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;}
   b[0].image=out.image;b[0].subresourceRange=outRange;b[0].oldLayout=b[0].newLayout=VK_IMAGE_LAYOUT_GENERAL;b[0].srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_MEMORY_WRITE_BIT;b[0].dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
   b[1].image=t.image;b[1].subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};b[1].oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;b[1].newLayout=VK_IMAGE_LAYOUT_GENERAL;b[1].srcAccessMask=VK_ACCESS_SHADER_READ_BIT;b[1].dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
   vk.cmdPipelineBarrier(cb,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,2,b);
   VkImageCopy c{};c.srcSubresource={VK_IMAGE_ASPECT_COLOR_BIT,out.range.baseMipLevel,out.range.baseArrayLayer,1};c.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};c.extent={out.width,out.height,1};
   vk.cmdCopyImage(cb,out.image,VK_IMAGE_LAYOUT_GENERAL,t.image,VK_IMAGE_LAYOUT_GENERAL,1,&c);
   b[0].srcAccessMask=VK_ACCESS_TRANSFER_READ_BIT;b[0].dstAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
   b[1].oldLayout=VK_IMAGE_LAYOUT_GENERAL;b[1].srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;b[1].dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
   vk.cmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,0,nullptr,0,nullptr,2,b);
   vk.cmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline);
   vk.cmdPushDescriptorSet(cb,VK_PIPELINE_BIND_POINT_COMPUTE,layout_,0,2,w);
   struct {uint32_t w,h;float sharp;uint32_t hdr;} push{out.width,out.height,strength(),isFloat(out.format)?1u:0u};
   vk.cmdPushConstants(cb,layout_,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),&push);
   vk.cmdDispatch(cb,(out.width+7)/8,(out.height+7)/8,1);
   b[0].srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;b[0].dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
   vk.cmdPipelineBarrier(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,b);
   if(!logged_){logged_=true;note("DLSS_SHARPEN active output="+std::to_string(out.width)+"x"+std::to_string(out.height)+" format="+std::to_string(out.format)+" hdr="+std::to_string(push.hdr));}
  }catch(const std::exception& e){note(std::string("DLSS_SHARPEN disabled: ")+e.what());ready_=false;}
 }
private:
 struct Temp {VkImage image{};VkDeviceMemory memory{};VkImageView view{};uint32_t width{},height{};VkFormat format{};};
 struct Vk {
  PFN_vkCreateDescriptorSetLayout createDescriptorSetLayout{};PFN_vkCreatePipelineLayout createPipelineLayout{};PFN_vkDestroyDescriptorSetLayout destroyDescriptorSetLayout{};PFN_vkDestroyPipelineLayout destroyPipelineLayout{};
  PFN_vkCmdPushDescriptorSetKHR cmdPushDescriptorSet{};PFN_vkDestroyPipeline destroyPipeline{};PFN_vkCreateShaderModule createShaderModule{};PFN_vkDestroyShaderModule destroyShaderModule{};PFN_vkCreateComputePipelines createComputePipelines{};
  PFN_vkCreateImage createImage{};PFN_vkGetImageMemoryRequirements getImageMemoryRequirements{};PFN_vkAllocateMemory allocateMemory{};PFN_vkBindImageMemory bindImageMemory{};PFN_vkCreateImageView createImageView{};
  PFN_vkCmdPipelineBarrier cmdPipelineBarrier{};PFN_vkCmdCopyImage cmdCopyImage{};PFN_vkCmdBindPipeline cmdBindPipeline{};PFN_vkDestroyImageView destroyImageView{};PFN_vkDestroyImage destroyImage{};PFN_vkFreeMemory freeMemory{};PFN_vkCmdPushConstants cmdPushConstants{};PFN_vkCmdDispatch cmdDispatch{};
 } vk;
 VkDevice device_{};PFN_vkGetDeviceProcAddr gdpa_{};VkPhysicalDeviceMemoryProperties memory_{};Log log_{};bool ready_{},logged_{};
 VkDescriptorSetLayout setLayout_{};VkPipelineLayout layout_{};
 std::map<VkFormat,VkPipeline> pipelines_;std::array<std::vector<Temp>,2> temps_{};std::map<VkFormat,bool> skipped_;
 void note(const std::string& s){if(log_)log_(s);}
 static void ok(VkResult r,const char* what){if(r!=VK_SUCCESS)throw std::runtime_error(std::string(what)+" result="+std::to_string(r));}
 template<class T>void get(T& out,const char* name){out=reinterpret_cast<T>(gdpa_(device_,name));if(!out)throw std::runtime_error(std::string("missing ")+name);}
 void load(){
  get(vk.createDescriptorSetLayout,"vkCreateDescriptorSetLayout");get(vk.createPipelineLayout,"vkCreatePipelineLayout");get(vk.destroyPipelineLayout,"vkDestroyPipelineLayout");get(vk.destroyDescriptorSetLayout,"vkDestroyDescriptorSetLayout");
  get(vk.cmdPushDescriptorSet,"vkCmdPushDescriptorSetKHR");get(vk.destroyPipeline,"vkDestroyPipeline");get(vk.createShaderModule,"vkCreateShaderModule");get(vk.destroyShaderModule,"vkDestroyShaderModule");get(vk.createComputePipelines,"vkCreateComputePipelines");
  get(vk.createImage,"vkCreateImage");get(vk.getImageMemoryRequirements,"vkGetImageMemoryRequirements");get(vk.allocateMemory,"vkAllocateMemory");get(vk.bindImageMemory,"vkBindImageMemory");get(vk.createImageView,"vkCreateImageView");
  get(vk.cmdPipelineBarrier,"vkCmdPipelineBarrier");get(vk.cmdCopyImage,"vkCmdCopyImage");get(vk.cmdBindPipeline,"vkCmdBindPipeline");get(vk.destroyImageView,"vkDestroyImageView");get(vk.destroyImage,"vkDestroyImage");get(vk.freeMemory,"vkFreeMemory");get(vk.cmdPushConstants,"vkCmdPushConstants");get(vk.cmdDispatch,"vkCmdDispatch");
 }
 static const char* formatQualifier(VkFormat f){switch(f){
  case VK_FORMAT_R16G16B16A16_SFLOAT:return "rgba16f";case VK_FORMAT_R32G32B32A32_SFLOAT:return "rgba32f";case VK_FORMAT_B10G11R11_UFLOAT_PACK32:return "r11f_g11f_b10f";
  case VK_FORMAT_R8G8B8A8_UNORM:return "rgba8";case VK_FORMAT_A2B10G10R10_UNORM_PACK32:return "rgb10_a2";default:return nullptr;}}
 static bool isFloat(VkFormat f){return f==VK_FORMAT_R16G16B16A16_SFLOAT||f==VK_FORMAT_R32G32B32A32_SFLOAT||f==VK_FORMAT_B10G11R11_UFLOAT_PACK32;}
 void skip(VkFormat f){if(!skipped_[f]){skipped_[f]=true;note("DLSS_SHARPEN skipped unsupported output format="+std::to_string(f));}}
 VkPipeline pipelineFor(VkFormat format,const char* qualifier){
  auto found=pipelines_.find(format);if(found!=pipelines_.end())return found->second;
  const std::string q=qualifier;
  const auto words=compileGlsl("#version 450\nlayout(local_size_x=8,local_size_y=8) in;\n"
   "layout(set=0,binding=0,"+q+") uniform readonly image2D src;\nlayout(set=0,binding=1,"+q+") uniform writeonly image2D dst;\n"
   R"(layout(push_constant) uniform P{uvec2 size;float sharp;uint hdr;} p;
vec3 tap(ivec2 q){q=clamp(q,ivec2(0),ivec2(p.size)-1);vec3 v=max(imageLoad(src,q).rgb,vec3(0));return p.hdr!=0u?v/(1.0+v):clamp(v,0.0,1.0);}
void main(){
 ivec2 q=ivec2(gl_GlobalInvocationID.xy);if(any(greaterThanEqual(uvec2(q),p.size)))return;
 vec3 a=tap(q+ivec2(-1,-1)),b=tap(q+ivec2(0,-1)),c=tap(q+ivec2(1,-1));
 vec3 d=tap(q+ivec2(-1,0)),e=tap(q),f=tap(q+ivec2(1,0));
 vec3 g=tap(q+ivec2(-1,1)),h=tap(q+ivec2(0,1)),i=tap(q+ivec2(1,1));
 vec3 mn=min(min(min(d,e),min(f,b)),h);mn+=min(mn,min(min(a,c),min(g,i)));
 vec3 mx=max(max(max(d,e),max(f,b)),h);mx+=max(mx,max(max(a,c),max(g,i)));
 vec3 amp=sqrt(clamp(min(mn,2.0-mx)/max(mx,vec3(1e-5)),0.0,1.0));
 vec3 w=amp*(-1.0/mix(8.0,5.0,p.sharp));
 vec3 r=clamp((b*w+d*w+f*w+h*w+e)/(1.0+4.0*w),0.0,1.0);
 if(p.hdr!=0u)r=r/max(1.0-r,vec3(1e-4));
 imageStore(dst,q,vec4(r,imageLoad(src,q).a));
}
)",spv::ExecutionModelGLCompute);
  VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};mi.codeSize=words.size()*4;mi.pCode=words.data();VkShaderModule module{};ok(vk.createShaderModule(device_,&mi,nullptr,&module),"cas module");
  VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};ci.stage={VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,nullptr,0,VK_SHADER_STAGE_COMPUTE_BIT,module,"main",nullptr};ci.layout=layout_;
  VkPipeline pipeline{};const auto r=vk.createComputePipelines(device_,VK_NULL_HANDLE,1,&ci,nullptr,&pipeline);vk.destroyShaderModule(device_,module,nullptr);ok(r,"cas pipeline");
  pipelines_[format]=pipeline;return pipeline;
 }
 void createTemp(Temp& t,const dlss::Resource& out){
  VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};ii.imageType=VK_IMAGE_TYPE_2D;ii.format=out.format;ii.extent={out.width,out.height,1};ii.mipLevels=1;ii.arrayLayers=1;ii.samples=VK_SAMPLE_COUNT_1_BIT;
  ii.tiling=VK_IMAGE_TILING_OPTIMAL;ii.usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;ii.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;
  ok(vk.createImage(device_,&ii,nullptr,&t.image),"temp image");VkMemoryRequirements r{};vk.getImageMemoryRequirements(device_,t.image,&r);
  uint32_t type=UINT32_MAX;for(uint32_t j=0;j<memory_.memoryTypeCount;++j)if((r.memoryTypeBits&(1u<<j))&&(memory_.memoryTypes[j].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)){type=j;break;}
  if(type==UINT32_MAX)throw std::runtime_error("no temp memory");VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ai.allocationSize=r.size;ai.memoryTypeIndex=type;ok(vk.allocateMemory(device_,&ai,nullptr,&t.memory),"temp memory");
  ok(vk.bindImageMemory(device_,t.image,t.memory,0),"temp bind");
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};vi.image=t.image;vi.viewType=VK_IMAGE_VIEW_TYPE_2D;vi.format=out.format;vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};ok(vk.createImageView(device_,&vi,nullptr,&t.view),"temp view");
  t.width=out.width;t.height=out.height;t.format=out.format;
 }
};
}
