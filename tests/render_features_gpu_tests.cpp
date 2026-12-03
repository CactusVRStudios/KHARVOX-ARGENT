#include <windows.h>
#include "../src/sfs/DlssSharpen.h"
#include "../src/sfs/GazeVrs.h"
#include <iostream>

static void check(bool ok,const char* message){if(!ok)throw std::runtime_error(message);}
static void ok(VkResult result){if(result!=VK_SUCCESS)throw std::runtime_error("Vulkan error "+std::to_string(result));}
static void report(const std::string& line){std::cout<<line<<std::endl;}
int main(){try{
    auto loader=LoadLibraryW(L"vulkan-1.dll");check(loader,"Vulkan loader unavailable");
    auto gipa=reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader,"vkGetInstanceProcAddr"));
    auto createInstance=reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr,"vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};app.apiVersion=VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};ici.pApplicationInfo=&app;
    VkInstance instance{};ok(createInstance(&ici,nullptr,&instance));
#define INSTANCE(name) auto name=reinterpret_cast<PFN_##name>(gipa(instance,#name));check(name,#name)
    INSTANCE(vkEnumeratePhysicalDevices);INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
    INSTANCE(vkGetPhysicalDeviceMemoryProperties);INSTANCE(vkGetPhysicalDeviceProperties);
    INSTANCE(vkCreateDevice);INSTANCE(vkDestroyInstance);INSTANCE(vkGetDeviceProcAddr);
    uint32_t count{};ok(vkEnumeratePhysicalDevices(instance,&count,nullptr));check(count,"No Vulkan GPU");
    std::vector<VkPhysicalDevice> physicals(count);ok(vkEnumeratePhysicalDevices(instance,&count,physicals.data()));
    VkPhysicalDevice physical{};uint32_t family=UINT32_MAX;
    for(auto candidate:physicals){
        uint32_t n{};vkGetPhysicalDeviceQueueFamilyProperties(candidate,&n,nullptr);
        std::vector<VkQueueFamilyProperties> props(n);vkGetPhysicalDeviceQueueFamilyProperties(candidate,&n,props.data());
        for(uint32_t i=0;i<n;++i)if((props[i].queueFlags&(VK_QUEUE_COMPUTE_BIT|VK_QUEUE_GRAPHICS_BIT))==(VK_QUEUE_COMPUTE_BIT|VK_QUEUE_GRAPHICS_BIT)){physical=candidate;family=i;break;}
        if(physical)break;
    }
    check(physical,"No compute queue");
    VkPhysicalDeviceProperties props{};vkGetPhysicalDeviceProperties(physical,&props);std::cout<<props.deviceName<<'\n';
    float priority=1;VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};qci.queueFamilyIndex=family;qci.queueCount=1;qci.pQueuePriorities=&priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};dci.queueCreateInfoCount=1;dci.pQueueCreateInfos=&qci;
    INSTANCE(vkEnumerateDeviceExtensionProperties);INSTANCE(vkGetPhysicalDeviceFeatures2);INSTANCE(vkGetPhysicalDeviceProperties2);
    uint32_t extensionCount{};ok(vkEnumerateDeviceExtensionProperties(physical,nullptr,&extensionCount,nullptr));
    std::vector<VkExtensionProperties> extensions(extensionCount);ok(vkEnumerateDeviceExtensionProperties(physical,nullptr,&extensionCount,extensions.data()));
    auto has=[&](const char* name){return std::any_of(extensions.begin(),extensions.end(),[&](const auto& e){return !std::strcmp(e.extensionName,name);});};
    std::vector<const char*> requested;
    const bool casCapable=has(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    if(casCapable)requested.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    VkPhysicalDeviceShadingRateImageFeaturesNV rate{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADING_RATE_IMAGE_FEATURES_NV};
    VkPhysicalDeviceShadingRateImagePropertiesNV properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADING_RATE_IMAGE_PROPERTIES_NV};
    if(has(VK_NV_SHADING_RATE_IMAGE_EXTENSION_NAME)){
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&rate};vkGetPhysicalDeviceFeatures2(physical,&features);
        VkPhysicalDeviceProperties2 limits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&properties};vkGetPhysicalDeviceProperties2(physical,&limits);
    }
    const bool vrsCapable=rate.shadingRateImage&&properties.shadingRatePaletteSize>=3;
    if(vrsCapable){requested.push_back(VK_NV_SHADING_RATE_IMAGE_EXTENSION_NAME);dci.pNext=&rate;}
    if(!casCapable&&!vrsCapable){vkDestroyInstance(instance,nullptr);FreeLibrary(loader);return 77;}
    dci.enabledExtensionCount=uint32_t(requested.size());dci.ppEnabledExtensionNames=requested.data();
    VkDevice device{};ok(vkCreateDevice(physical,&dci,nullptr,&device));
#define DEVICE(name) auto name=reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device,#name));check(name,#name)
    DEVICE(vkGetDeviceQueue);DEVICE(vkDestroyDevice);DEVICE(vkCreateCommandPool);DEVICE(vkDestroyCommandPool);
    DEVICE(vkAllocateCommandBuffers);DEVICE(vkResetCommandBuffer);DEVICE(vkBeginCommandBuffer);DEVICE(vkEndCommandBuffer);
    DEVICE(vkQueueSubmit);DEVICE(vkQueueWaitIdle);DEVICE(vkCreateBuffer);DEVICE(vkDestroyBuffer);
    DEVICE(vkGetBufferMemoryRequirements);DEVICE(vkAllocateMemory);DEVICE(vkFreeMemory);DEVICE(vkBindBufferMemory);
    DEVICE(vkMapMemory);DEVICE(vkUnmapMemory);DEVICE(vkCreateImage);DEVICE(vkDestroyImage);
    DEVICE(vkGetImageMemoryRequirements);DEVICE(vkBindImageMemory);DEVICE(vkCmdPipelineBarrier);
    DEVICE(vkCmdClearColorImage);DEVICE(vkCmdCopyImageToBuffer);
    VkQueue queue{};vkGetDeviceQueue(device,family,0,&queue);
    VkPhysicalDeviceMemoryProperties memory{};vkGetPhysicalDeviceMemoryProperties(physical,&memory);
    auto allocate=[&](VkMemoryRequirements req,VkMemoryPropertyFlags flags){
        uint32_t type=UINT32_MAX;for(uint32_t i=0;i<memory.memoryTypeCount;++i)
            if((req.memoryTypeBits&(1u<<i))&&(memory.memoryTypes[i].propertyFlags&flags)==flags){type=i;break;}
        check(type!=UINT32_MAX,"Memory type unavailable");VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ai.allocationSize=req.size;ai.memoryTypeIndex=type;VkDeviceMemory out{};ok(vkAllocateMemory(device,&ai,nullptr,&out));return out;
    };
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};pci.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;pci.queueFamilyIndex=family;
    VkCommandPool pool{};ok(vkCreateCommandPool(device,&pci,nullptr,&pool));
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};cai.commandPool=pool;cai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;cai.commandBufferCount=1;
    VkCommandBuffer cb{};ok(vkAllocateCommandBuffers(device,&cai,&cb));

    DEVICE(vkCreateImageView);DEVICE(vkDestroyImageView);DEVICE(vkCmdCopyBufferToImage);
    auto begin=[&]{ok(vkResetCommandBuffer(cb,0));VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};ok(vkBeginCommandBuffer(cb,&info));};
    auto submit=[&]{ok(vkEndCommandBuffer(cb));VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};info.commandBufferCount=1;info.pCommandBuffers=&cb;ok(vkQueueSubmit(queue,1,&info,VK_NULL_HANDLE));ok(vkQueueWaitIdle(queue));};
    if(casCapable){
        argent::sfs::DlssSharpen cas;cas.init(device,vkGetDeviceProcAddr,memory,report);check(cas.ready(),"CAS setup");
        constexpr uint32_t w=8,h=8;constexpr size_t eyeBytes=w*h*4,total=2*eyeBytes;
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};bi.size=2*total;bi.usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkBuffer staging{};ok(vkCreateBuffer(device,&bi,nullptr,&staging));VkMemoryRequirements req{};vkGetBufferMemoryRequirements(device,staging,&req);
        auto host=allocate(req,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);ok(vkBindBufferMemory(device,staging,host,0));
        void* mapped{};ok(vkMapMemory(device,host,0,2*total,0,&mapped));auto pixels=static_cast<uint8_t*>(mapped);
        constexpr size_t center=4*(w*4+4);
        for(unsigned eye=0;eye<2;++eye){
            auto p=pixels+eye*eyeBytes;
            std::fill(p,p+eyeBytes,uint8_t(64));
            for(size_t i=3;i<eyeBytes;i+=4)p[i]=123;
            p[center+eye]=128;
        }
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};ci.imageType=VK_IMAGE_TYPE_2D;ci.format=VK_FORMAT_R8G8B8A8_UNORM;ci.extent={w,h,1};ci.mipLevels=1;ci.arrayLayers=2;ci.samples=VK_SAMPLE_COUNT_1_BIT;
        ci.usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_STORAGE_BIT;
        VkImage image{};ok(vkCreateImage(device,&ci,nullptr,&image));vkGetImageMemoryRequirements(device,image,&req);auto imageMemory=allocate(req,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);ok(vkBindImageMemory(device,image,imageMemory,0));
        begin();
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;barrier.image=image;barrier.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,2};barrier.newLayout=VK_IMAGE_LAYOUT_GENERAL;barrier.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
        VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,2};copy.imageExtent=ci.extent;
        vkCmdCopyBufferToImage(cb,staging,image,VK_IMAGE_LAYOUT_GENERAL,1,&copy);
        VkImageView views[2]{};
        for(unsigned eye=0;eye<2;++eye){
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};vi.image=image;vi.viewType=VK_IMAGE_VIEW_TYPE_2D;vi.format=ci.format;vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,eye,1};ok(vkCreateImageView(device,&vi,nullptr,&views[eye]));
            argent::dlss::Resource out{};out.view=views[eye];out.image=image;out.range=vi.subresourceRange;out.format=ci.format;out.width=w;out.height=h;
            cas.record(cb,out,int(eye));
        }
        copy.bufferOffset=total;vkCmdCopyImageToBuffer(cb,image,VK_IMAGE_LAYOUT_GENERAL,staging,1,&copy);
        VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER};read.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;read.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&read,0,nullptr,0,nullptr);submit();
        for(unsigned eye=0;eye<2;++eye){
            const auto p=pixels+total+eye*eyeBytes+center;
            check(p[eye]>128&&p[1-eye]==64&&p[3]==123,"CAS detail, eye isolation or alpha incorrect");
        }
        cas.shutdown();for(auto v:views)vkDestroyImageView(device,v,nullptr);
        vkDestroyImage(device,image,nullptr);vkFreeMemory(device,imageMemory,nullptr);
        vkUnmapMemory(device,host);vkDestroyBuffer(device,staging,nullptr);vkFreeMemory(device,host,nullptr);
        report("Per-eye CAS GPU readback passed");
    }
    if(vrsCapable){
        std::recursive_mutex queueMutex;
        auto& vrs=argent::sfs::GazeVrs::instance();
        for(int pass=0;pass<2;++pass){
            check(vrs.init(device,vkGetDeviceProcAddr,nullptr,memory,properties.shadingRateTexelSize,family,&queueMutex,report),"VRS setup");
            XrView views[2]{};for(auto& v:views){v.pose.orientation.w=1;v.fov={-.8f,.8f,.8f,-.8f};}
            argent::gaze::publish(views,{0,0,-1},pass!=0);
            begin();vrs.menu(false);vrs.bind(cb,{{0,0},{512,512}});vrs.gazeChanged();vrs.menu(true);vrs.bind(cb,{{0,0},{512,512}});
            {std::lock_guard<std::recursive_mutex> lock(queueMutex);submit();}
            vrs.stopWorker(device);ok(vkQueueWaitIdle(queue));vrs.releaseIdle(device);
        }
        report("VRS setup, binding, shutdown and restart passed");
    }
    vkDestroyCommandPool(device,pool,nullptr);vkDestroyDevice(device,nullptr);vkDestroyInstance(instance,nullptr);FreeLibrary(loader);return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<std::endl;return 1;}}
