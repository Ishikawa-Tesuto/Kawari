#include "studio_items_vk.hpp"
#include "studio_items.hpp"
#include "studio_controls.hpp"
#include "studio_items_shaders.hpp"
#include <map>
#include <array>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <cstring>
namespace studio { namespace items { namespace {
VkPhysicalDevice gpu{};VkDevice dev{};VkQueue queue{};VkCommandPool pool{};VkDescriptorSetLayout setlayout{};VkDescriptorPool descriptors{};VkPipelineLayout layout{};VkSampler sampler{};VkPipeline front{},back{};VkFormat current{};bool disabled=false;
using Clock=std::chrono::steady_clock;
unsigned qfamily=0;
constexpr unsigned frame_count = 3;
constexpr unsigned scene_texture_limit = 32;
constexpr size_t no_animation_frame = size_t(-1);
struct Upload {
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    void* mapped = nullptr;
};
struct Texture {
    Pixels pixels;
    VkImage image{};
    VkImageView view{};
    VkDeviceMemory memory{};
    VkDescriptorSet set{};
    // Allocate a staging buffer only if this texture is uploaded in the slot.
    std::array<Upload, frame_count> uploads{};
    size_t animation_frame = no_animation_frame;
    Clock::time_point start = Clock::now();
    ~Texture();
};
struct Frame {
    VkCommandBuffer commands{};
    VkFence fence{};
    VkImage target{};
    VkImageView target_view{};
    std::vector<std::shared_ptr<Texture>> textures;
    bool pending = false;
};
std::array<Frame, frame_count> frames;
unsigned next_frame = 0;
PFN_vkCmdBeginRenderingKHR begin_rendering{};
PFN_vkCmdEndRenderingKHR end_rendering{};
std::map<std::string,std::shared_ptr<Texture>> cache;
std::map<std::string,std::string> failures;
using CubismModel=Live2D::Cubism::Framework::CubismModel;
struct MeshFrame {
    const CubismModel* model=nullptr;
    const CubismModel* catalog_model=nullptr;
    std::vector<std::string> ids;
    std::map<std::string,int> indices;
    std::array<float,16> projection{};
    float aspect=1;
} mesh_frame;

const std::string& mesh_model_path(){
    const auto& original=active_original_model();
    return original.empty()?active_runtime_model():original;
}
struct Geometry {
    const float* vertices;
    const unsigned short* indices;
    int vertex_count,triangle_count;

    explicit Geometry(int index) :
        vertices(mesh_frame.model->GetDrawableVertices(index)),
        indices(mesh_frame.model->GetDrawableVertexIndices(index)),
        vertex_count(mesh_frame.model->GetDrawableVertexCount(index)),
        triangle_count(mesh_frame.model->GetDrawableVertexIndexCount(index)/3) {}

    bool project(unsigned triangle,Triangle& out)const{
        if(!vertices||!indices||triangle_count<=0||triangle>=unsigned(triangle_count))return false;
        for(unsigned k=0;k<3;++k){
            const int index=indices[triangle*3+k];
            if(index>=vertex_count||!project_vertex(mesh_frame.projection.data(),mesh_frame.aspect,
                    {vertices[index*2],vertices[index*2+1]},out.vertices[k]))return false;
        }
        return true;
    }
};
bool find_anchor(int mesh,Point point,bool inside_only,Anchor& result){
    const Geometry geometry(mesh);
    float best=std::numeric_limits<float>::infinity();
    for(int index=0;index<geometry.triangle_count;++index){
        Triangle triangle;Anchor anchor;float distance;
        if(!geometry.project(unsigned(index),triangle)||!bind_triangle(triangle,point,inside_only,anchor,distance)||distance>=best)continue;
        best=distance;anchor.triangle=unsigned(index);result=anchor;
        if(best==0.f)break;
    }
    return std::isfinite(best);
}
bool resolve_frame(const MeshBinding& binding,AttachmentFrame& frame){
    if(!mesh_frame.model||binding.model!=mesh_model_path())return false;
    const auto mesh=mesh_frame.indices.find(binding.id);
    if(mesh==mesh_frame.indices.end())return false;
    Triangle triangle;
    return Geometry(mesh->second).project(binding.anchor.triangle,triangle)&&attachment_frame(triangle,binding.anchor,frame);
}
bool item_pose(const Item& item,Pose& out){
    if(item.mesh){
        AttachmentFrame frame;
        if(!resolve_frame(item.mesh,frame))return false;
        out=mesh_pose(item,frame,mesh_frame.aspect);
    }else{
        float x,y;camera_offset(x,y);out=pose(item,camera_scale(),x,y);
    }
    return std::isfinite(out.x)&&std::isfinite(out.y)&&std::isfinite(out.size)&&out.size>0.f;
}
bool bind_mesh(Item& item,const std::string& id,const Anchor& anchor,const Pose& visible){
    Item next=item;
    next.attached=false;next.mesh={mesh_model_path(),id,anchor};
    AttachmentFrame frame;
    if(!resolve_frame(next.mesh,frame))return false;
    fit_mesh(next,visible,frame,mesh_frame.aspect);
    if(!valid(next))return false;
    item=std::move(next);
    return true;
}

void ck(VkResult r){if(r!=VK_SUCCESS)throw std::runtime_error("Vulkan item resource error "+std::to_string(int(r)));}
uint32_t memory(uint32_t bits,VkMemoryPropertyFlags flags){VkPhysicalDeviceMemoryProperties p;vkGetPhysicalDeviceMemoryProperties(gpu,&p);for(uint32_t i=0;i<p.memoryTypeCount;++i)if((bits&(1u<<i))&&(p.memoryTypes[i].propertyFlags&flags)==flags)return i;throw std::runtime_error("No item memory type");}
VkDeviceMemory alloc(VkMemoryRequirements r,VkMemoryPropertyFlags flags){VkMemoryAllocateInfo a{};a.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;a.allocationSize=r.size;a.memoryTypeIndex=memory(r.memoryTypeBits,flags);VkDeviceMemory m{};ck(vkAllocateMemory(dev,&a,nullptr,&m));return m;}
VkImageView view(VkImage image,VkFormat format){VkImageViewCreateInfo a{};a.sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;a.image=image;a.viewType=VK_IMAGE_VIEW_TYPE_2D;a.format=format;a.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};VkImageView v{};ck(vkCreateImageView(dev,&a,nullptr,&v));return v;}
Texture::~Texture() {
    if (!dev) return;
    if (set) vkFreeDescriptorSets(dev, descriptors, 1, &set);
    for (auto& upload : uploads) {
        if (upload.mapped) vkUnmapMemory(dev, upload.memory);
        if (upload.buffer) vkDestroyBuffer(dev, upload.buffer, nullptr);
        if (upload.memory) vkFreeMemory(dev, upload.memory, nullptr);
    }
    if (view) vkDestroyImageView(dev, view, nullptr);
    if (image) vkDestroyImage(dev, image, nullptr);
    if (memory) vkFreeMemory(dev, memory, nullptr);
}
void release_frame(Frame& frame) {
    frame.textures.clear();
    frame.pending = false;
}
void release_target_view(Frame& frame) {
    if (frame.target_view) vkDestroyImageView(dev, frame.target_view, nullptr);
    frame.target_view = VK_NULL_HANDLE;
    frame.target = VK_NULL_HANDLE;
}
// If the completion status is unknown, the frame's resources cannot be freed.
void check_completion(VkResult result) {
    if (result != VK_SUCCESS) {
        std::fprintf(stderr, "[items] Could not confirm frame completion (%d)\n", int(result));
        std::abort();
    }
}
void poll_frames() {
    for (auto& frame : frames) {
        if (!frame.pending) continue;
        const auto result = vkGetFenceStatus(dev, frame.fence);
        if (result == VK_NOT_READY) continue;
        check_completion(result);
        release_frame(frame);
    }
}
void wait_frame(Frame& frame) {
    if (!frame.pending) return;
    check_completion(vkWaitForFences(dev, 1, &frame.fence, VK_TRUE, UINT64_MAX));
    release_frame(frame);
}
VkShaderModule shader(const uint32_t* code,size_t size){VkShaderModuleCreateInfo s{};s.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;s.codeSize=size;s.pCode=code;VkShaderModule m{};ck(vkCreateShaderModule(dev,&s,nullptr,&m));return m;}
VkPipeline pipeline(VkFormat fmt,bool behind){VkShaderModule v{},f{};VkPipeline p{};try{v=shader(items_vert,sizeof(items_vert));f=shader(items_frag,sizeof(items_frag));VkPipelineShaderStageCreateInfo stages[2]{};for(auto& s:stages){s.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;s.pName="main";}stages[0].stage=VK_SHADER_STAGE_VERTEX_BIT;stages[0].module=v;stages[1].stage=VK_SHADER_STAGE_FRAGMENT_BIT;stages[1].module=f;
VkPipelineVertexInputStateCreateInfo vi{};vi.sType=VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;VkPipelineInputAssemblyStateCreateInfo ia{};ia.sType=VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;ia.topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;VkPipelineViewportStateCreateInfo vp{};vp.sType=VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;vp.viewportCount=vp.scissorCount=1;VkPipelineRasterizationStateCreateInfo rs{};rs.sType=VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;rs.polygonMode=VK_POLYGON_MODE_FILL;rs.cullMode=VK_CULL_MODE_NONE;rs.lineWidth=1;VkPipelineMultisampleStateCreateInfo ms{};ms.sType=VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;ms.rasterizationSamples=VK_SAMPLE_COUNT_1_BIT;VkPipelineColorBlendAttachmentState a{};a.blendEnable=VK_TRUE;a.srcColorBlendFactor=a.srcAlphaBlendFactor=behind?VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:VK_BLEND_FACTOR_ONE;a.dstColorBlendFactor=a.dstAlphaBlendFactor=behind?VK_BLEND_FACTOR_ONE:VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;a.colorBlendOp=a.alphaBlendOp=VK_BLEND_OP_ADD;a.colorWriteMask=15;VkPipelineColorBlendStateCreateInfo cb{};cb.sType=VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;cb.attachmentCount=1;cb.pAttachments=&a;VkDynamicState states[]={VK_DYNAMIC_STATE_VIEWPORT,VK_DYNAMIC_STATE_SCISSOR};VkPipelineDynamicStateCreateInfo ds{};ds.sType=VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;ds.dynamicStateCount=2;ds.pDynamicStates=states;VkPipelineRenderingCreateInfoKHR ri{};ri.sType=VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;ri.colorAttachmentCount=1;ri.pColorAttachmentFormats=&fmt;VkGraphicsPipelineCreateInfo pi{};pi.sType=VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;pi.pNext=&ri;pi.stageCount=2;pi.pStages=stages;pi.pVertexInputState=&vi;pi.pInputAssemblyState=&ia;pi.pViewportState=&vp;pi.pRasterizationState=&rs;pi.pMultisampleState=&ms;pi.pColorBlendState=&cb;pi.pDynamicState=&ds;pi.layout=layout;ck(vkCreateGraphicsPipelines(dev,VK_NULL_HANDLE,1,&pi,nullptr,&p));}catch(...){if(v)vkDestroyShaderModule(dev,v,nullptr);if(f)vkDestroyShaderModule(dev,f,nullptr);throw;}vkDestroyShaderModule(dev,v,nullptr);vkDestroyShaderModule(dev,f,nullptr);return p;}
void prepare(VkFormat format) {
    if (!pool) {
        begin_rendering = reinterpret_cast<PFN_vkCmdBeginRenderingKHR>(vkGetDeviceProcAddr(dev, "vkCmdBeginRenderingKHR"));
        end_rendering = reinterpret_cast<PFN_vkCmdEndRenderingKHR>(vkGetDeviceProcAddr(dev, "vkCmdEndRenderingKHR"));
        if (!begin_rendering || !end_rendering) {
            begin_rendering = reinterpret_cast<PFN_vkCmdBeginRenderingKHR>(vkGetDeviceProcAddr(dev, "vkCmdBeginRendering"));
            end_rendering = reinterpret_cast<PFN_vkCmdEndRenderingKHR>(vkGetDeviceProcAddr(dev, "vkCmdEndRendering"));
        }
        if (!begin_rendering || !end_rendering) throw std::runtime_error("Dynamic rendering unavailable");

        VkCommandPoolCreateInfo commands{};
        commands.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        commands.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        commands.queueFamilyIndex = qfamily;
        ck(vkCreateCommandPool(dev, &commands, nullptr, &pool));
        VkCommandBufferAllocateInfo allocate{};
        allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocate.commandPool = pool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = frame_count;
        std::array<VkCommandBuffer, frame_count> buffers{};
        ck(vkAllocateCommandBuffers(dev, &allocate, buffers.data()));
        VkFenceCreateInfo fence_info{};
        fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        for (unsigned i=0; i<frame_count; ++i) {
            frames[i].commands = buffers[i];
            ck(vkCreateFence(dev, &fence_info, nullptr, &frames[i].fence));
        }

        VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                               VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo descriptor_layout{};
        descriptor_layout.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        descriptor_layout.bindingCount = 1;
        descriptor_layout.pBindings = &binding;
        ck(vkCreateDescriptorSetLayout(dev, &descriptor_layout, nullptr, &setlayout));

        // An in-flight frame can retain textures already removed from the scene.
        constexpr unsigned max_sets = scene_texture_limit * (frame_count + 1);
        VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,max_sets};
        VkDescriptorPoolCreateInfo descriptor_pool{};
        descriptor_pool.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        descriptor_pool.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        descriptor_pool.maxSets = max_sets;
        descriptor_pool.poolSizeCount = 1;
        descriptor_pool.pPoolSizes = &pool_size;
        ck(vkCreateDescriptorPool(dev, &descriptor_pool, nullptr, &descriptors));

        VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,0,32};
        VkPipelineLayoutCreateInfo pipeline_layout{};
        pipeline_layout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pipeline_layout.setLayoutCount = 1;
        pipeline_layout.pSetLayouts = &setlayout;
        pipeline_layout.pushConstantRangeCount = 1;
        pipeline_layout.pPushConstantRanges = &push;
        ck(vkCreatePipelineLayout(dev, &pipeline_layout, nullptr, &layout));

        VkSamplerCreateInfo sampling{};
        sampling.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sampling.magFilter = sampling.minFilter = VK_FILTER_LINEAR;
        sampling.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sampling.addressModeU = sampling.addressModeV = sampling.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        ck(vkCreateSampler(dev, &sampling, nullptr, &sampler));
    }
    if (current == format) return;
    wait_frames();
    if (front) vkDestroyPipeline(dev, front, nullptr);
    if (back) vkDestroyPipeline(dev, back, nullptr);
    front = back = VK_NULL_HANDLE;
    front = pipeline(format, false);
    back = pipeline(format, true);
    current = format;
}

void make_texture(Texture& t) {
    VkImageCreateInfo image{};
    image.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = {uint32_t(t.pixels.w), uint32_t(t.pixels.h), 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ck(vkCreateImage(dev, &image, nullptr, &t.image));
    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(dev, t.image, &requirements);
    t.memory = alloc(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    ck(vkBindImageMemory(dev, t.image, t.memory, 0));
    t.view = view(t.image, image.format);

    VkDescriptorSetAllocateInfo descriptor{};
    descriptor.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    descriptor.descriptorPool = descriptors;
    descriptor.descriptorSetCount = 1;
    descriptor.pSetLayouts = &setlayout;
    // Assign only on success. Stack unwinding frees partially created textures.
    VkDescriptorSet set{};
    ck(vkAllocateDescriptorSets(dev, &descriptor, &set));
    t.set = set;
    VkDescriptorImageInfo texture{sampler,t.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = t.set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &texture;
    vkUpdateDescriptorSets(dev, 1, &write, 0, nullptr);
}

void prepare_upload(Upload& upload, size_t bytes) {
    if (upload.mapped) return;
    VkBufferCreateInfo buffer{};
    buffer.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buffer.size = bytes;
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    ck(vkCreateBuffer(dev, &buffer, nullptr, &upload.buffer));
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(dev, upload.buffer, &requirements);
    upload.memory = alloc(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    ck(vkBindBufferMemory(dev, upload.buffer, upload.memory, 0));
    void* mapped = nullptr;
    ck(vkMapMemory(dev, upload.memory, 0, VK_WHOLE_SIZE, 0, &mapped));
    upload.mapped = mapped;
}

void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
             VkAccessFlags from, VkAccessFlags to) {
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = old_layout;
    b.newLayout = new_layout;
    b.srcAccessMask = from;
    b.dstAccessMask = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);
}

void upload_frame(Texture& t, const Frame& frame, unsigned slot, Clock::time_point now) {
    const auto index = frame_at(t.pixels, std::chrono::duration_cast<std::chrono::milliseconds>(now-t.start).count());
    if (t.animation_frame == index) return;
    const auto& pixels = t.pixels.frames[index];
    auto& upload = t.uploads[slot];
    prepare_upload(upload, pixels.size());
    std::memcpy(upload.mapped, pixels.data(), pixels.size());

    const bool first = t.animation_frame == no_animation_frame;
    const auto cmd = frame.commands;
    barrier(cmd, t.image, first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, first ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
    copy.imageExtent = {uint32_t(t.pixels.w),uint32_t(t.pixels.h),1};
    vkCmdCopyBufferToImage(cmd, upload.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    t.animation_frame = index;
}

bool visible(const Item& item) { return item.visible && item.opacity > 0; }

void draw(VkCommandBuffer cmd, const Item& item, float aspect) {
    const auto entry = cache.find(item.path);
    if (!visible(item) || entry == cache.end()) return;
    const auto& texture = *entry->second;
    Pose pose{};
    if (!item_pose(item, pose)) return;
    const float constants[] = {pose.x,-pose.y,pose.size*float(texture.pixels.w)/texture.pixels.h/aspect,
                               pose.size,pose.angle*.01745329252f,item.opacity,aspect,0};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &texture.set, 0, nullptr);
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(constants), constants);
    vkCmdDraw(cmd, 6, 1, 0, 0);
}
}
void begin_mesh_frame(){mesh_frame.model=nullptr;}

void capture_mesh_frame(const CubismModel& model,const float* projection,unsigned width,unsigned height){
    if(mesh_frame.model||!width||!height)return;
    if(mesh_frame.catalog_model!=&model){
        mesh_frame.catalog_model=&model;mesh_frame.ids.clear();mesh_frame.indices.clear();
        for(int i=0;i<model.GetDrawableCount();++i){
            const auto handle=model.GetDrawableId(i);
            if(!handle)continue;
            const std::string id=handle->GetString().GetRawString();
            if(clean_field(id,1024)&&mesh_frame.indices.emplace(id,i).second)mesh_frame.ids.push_back(id);
        }
        std::sort(mesh_frame.ids.begin(),mesh_frame.ids.end());
    }
    mesh_frame.model=&model;
    mesh_frame.aspect=float(width)/height;
    std::copy_n(projection,16,mesh_frame.projection.begin());
}
void forget_mesh_model(const CubismModel* model){
    if(mesh_frame.catalog_model==model)mesh_frame={};
}
const std::vector<std::string>& artmesh_ids(){
    static const std::vector<std::string> empty;
    return mesh_frame.model?mesh_frame.ids:empty;
}
bool mesh_available(const Item& item){
    AttachmentFrame frame;
    return item.mesh&&resolve_frame(item.mesh,frame);
}
bool attach_to_mesh(Item& item,const std::string& id){
    if(!mesh_frame.model||item.locked)return false;
    const auto mesh=mesh_frame.indices.find(id);
    if(mesh==mesh_frame.indices.end())return false;
    Pose visible{0,0,item.size,item.angle};
    const bool was_visible=item_pose(item,visible);
    Anchor anchor;
    if(!find_anchor(mesh->second,{visible.x*mesh_frame.aspect,visible.y},false,anchor))return false;
    if(!was_visible){
        Triangle triangle;AttachmentFrame frame;
        if(!Geometry(mesh->second).project(anchor.triangle,triangle)||!attachment_frame(triangle,anchor,frame))return false;
        visible.x=frame.origin.x/mesh_frame.aspect;visible.y=frame.origin.y;
    }
    return bind_mesh(item,id,anchor,visible);
}
bool pick_artmesh(Item& item,float canvas_x,float canvas_y){
    if(!mesh_frame.model||item.locked)return false;
    const auto& model=*mesh_frame.model;
    const int* orders=model.GetRenderOrders();
    if(!orders)return false;
    int best=-1;Anchor anchor;
    for(int index=0;index<model.GetDrawableCount();++index){
        if((best>=0&&orders[index]<=orders[best])||!model.GetDrawableDynamicFlagIsVisible(index)||
           model.GetDrawableOpacity(index)<=.001f)continue;
        Anchor candidate;
        if(find_anchor(index,{canvas_x*mesh_frame.aspect,canvas_y},true,candidate)){
            best=index;anchor=candidate;
        }
    }
    if(best<0)return false;
    const auto id=model.GetDrawableId(best);
    if(!id)return false;
    Pose visible{canvas_x,canvas_y,item.size,item.angle};
    item_pose(item,visible);
    return bind_mesh(item,id->GetString().GetRawString(),anchor,visible);
}
bool attach_to_root(Item& item,bool root){
    if(item.locked)return false;
    Pose visible{0,0,item.size,item.angle};
    item_pose(item,visible);
    Item next=item;
    next.mesh={};next.attached=false;
    next.x=visible.x;next.y=visible.y;next.size=visible.size;next.angle=std::remainder(visible.angle,360.f);
    float x,y;camera_offset(x,y);attach(next,root,camera_scale(),x,y);
    if(!valid(next))return false;
    item=std::move(next);
    return true;
}
bool move_item(Item& item,float dx,float dy){
    if(item.locked||(dx==0.f&&dy==0.f)||!finite({dx,dy}))return false;
    Point delta(dx,dy);
    if(item.mesh){
        AttachmentFrame frame;
        if(!resolve_frame(item.mesh,frame))return false;
        delta=frame.inverse({dx*mesh_frame.aspect,dy});
    }else if(item.attached)delta=delta*(1.f/camera_scale());
    if(!finite(delta))return false;
    item.x=std::max(-10000.f,std::min(10000.f,item.x+delta.x));
    item.y=std::max(-10000.f,std::min(10000.f,item.y+delta.y));
    return true;
}

void init(VkPhysicalDevice physical, VkDevice device, VkQueue graphics, unsigned family) {
    // An SDK fatal exit can bypass shutdown while GPU work is still pending.
    // Static C++ destructors must leave Vulkan cleanup to process teardown then.
    static const int exit_handler = std::atexit([] { dev = VK_NULL_HANDLE; });
    if (exit_handler) std::abort();
    gpu = physical;
    dev = device;
    queue = graphics;
    qfamily = family;
    disabled = false;
}

void wait_frames() {
    for (auto& frame : frames) {
        wait_frame(frame);
        release_target_view(frame);
    }
}

void shutdown() {
    mesh_frame = {};
    if (!dev) return;
    wait_frames();
    cache.clear();
    failures.clear();
    for (auto& frame : frames) {
        if (frame.fence) vkDestroyFence(dev, frame.fence, nullptr);
        frame = {};
    }
    if (front) vkDestroyPipeline(dev, front, nullptr);
    if (back) vkDestroyPipeline(dev, back, nullptr);
    if (layout) vkDestroyPipelineLayout(dev, layout, nullptr);
    if (descriptors) vkDestroyDescriptorPool(dev, descriptors, nullptr);
    if (setlayout) vkDestroyDescriptorSetLayout(dev, setlayout, nullptr);
    if (sampler) vkDestroySampler(dev, sampler, nullptr);
    if (pool) vkDestroyCommandPool(dev, pool, nullptr);
    front = back = VK_NULL_HANDLE;
    layout = VK_NULL_HANDLE;
    descriptors = VK_NULL_HANDLE;
    setlayout = VK_NULL_HANDLE;
    sampler = VK_NULL_HANDLE;
    pool = VK_NULL_HANDLE;
    current = VK_FORMAT_UNDEFINED;
    dev = VK_NULL_HANDLE;
    next_frame = 0;
}

void render(VkImage target, VkFormat format, unsigned width, unsigned height) {
    if (!dev) return;
    poll_frames();
    if (disabled || !target || !width || !height) return;

    auto& s = scene();
    auto rows = s.rows;
    const auto& model = mesh_model_path();
    rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const Item& item) {
        return item.mesh && item.mesh.model != model;
    }), rows.end());
    const auto now = Clock::now();
    for (auto& item : rows) item = effective(item, editor_runtime(), now);

    auto used = [&](const std::string& path) {
        return std::any_of(rows.begin(), rows.end(), [&](const Item& item) { return item.path == path; });
    };
    for (auto it = cache.begin(); it != cache.end();) {
        if (used(it->first)) {
            ++it;
        } else {
            // Pending frames retain the GPU resources. They no longer need the
            // decoded CPU frames once the texture leaves the scene.
            it->second->pixels.frames.clear();
            it = cache.erase(it);
        }
    }
    for (auto it = failures.begin(); it != failures.end();) {
        if (used(it->first)) ++it;
        else it = failures.erase(it);
    }
    if (std::none_of(rows.begin(), rows.end(), visible)) return;

    auto& frame = frames[next_frame];
    // If the GPU is behind, wait for the oldest item pass only. Dropping the
    // pass here would make props disappear from the preview and broadcast.
    wait_frame(frame);
    try {
        prepare(format);
        size_t bytes = 0;
        auto decoded_bytes = [](const Pixels& pixels) {
            return size_t(pixels.w) * pixels.h * 4 * pixels.frames.size();
        };
        for (const auto& entry : cache) bytes += decoded_bytes(entry.second->pixels);
        for (const auto& item : rows) {
            if (!item.visible || cache.count(item.path) || failures.count(item.path)) continue;
            auto texture = std::make_shared<Texture>();
            std::string message;
            if (!load_pixels(item.path, texture->pixels, message)) {
                failures[item.path] = s.error = message;
                continue;
            }
            const auto size = decoded_bytes(texture->pixels);
            if (bytes + size > 256u * 1024u * 1024u) {
                failures[item.path] = s.error = "Scene image budget exceeded (256 MiB)";
                continue;
            }
            make_texture(*texture);
            cache.emplace(item.path, std::move(texture));
            bytes += size;
        }
        if (cache.empty()) return;

        if (frame.target != target) {
            release_target_view(frame);
            frame.target_view = view(target, format);
            frame.target = target;
        }
        const auto cmd = frame.commands;
        ck(vkResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        ck(vkBeginCommandBuffer(cmd, &begin));
        for (const auto& entry : cache) {
            if (std::any_of(rows.begin(), rows.end(), [&](const Item& item) {
                return item.path == entry.first && visible(item);
            })) {
                frame.textures.push_back(entry.second);
                upload_frame(*entry.second, frame, next_frame, now);
            }
        }
        barrier(cmd, target, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfoKHR attachment{};
        attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
        attachment.imageView = frame.target_view;
        attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfoKHR rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO_KHR;
        rendering.renderArea.extent = {width,height};
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &attachment;
        begin_rendering(cmd, &rendering);

        VkViewport viewport{0,0,float(width),float(height),0,1};
        VkRect2D scissor{{0,0},{width,height}};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        const float aspect = float(width) / height;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, back);
        for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
            if (it->behind) draw(cmd, *it, aspect);
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, front);
        for (const auto& item : rows) {
            if (!item.behind) draw(cmd, item, aspect);
        }
        end_rendering(cmd);
        barrier(cmd, target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        ck(vkEndCommandBuffer(cmd));

        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        ck(vkResetFences(dev, 1, &frame.fence));
        const auto result = vkQueueSubmit(queue, 1, &submit, frame.fence);
        if (result == VK_ERROR_DEVICE_LOST) check_completion(result);
        ck(result);
        frame.pending = true;
        next_frame = (next_frame + 1) % frame_count;
    } catch (const std::exception& error) {
        release_frame(frame);
        release_target_view(frame);
        s.error = error.what();
        std::fprintf(stderr, "[items] %s\n", error.what());
        disabled = true;
    }
}
}}
