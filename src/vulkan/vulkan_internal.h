#pragma once

#include "opal_internal.h"

#include <volk.h>

#ifdef OPAL_HAS_VMA
#include "vk_mem_alloc.h"
#endif

#include "common/bump.h"
#include "common/heap.h"
#include "common/pool.h"

typedef struct VolkDeviceTable VolkDeviceTable;

typedef enum Vulkan_ResourceType_t
{
	VULKAN_RESOURCE_TYPE_LINEAR = 1,
	VULKAN_RESOURCE_TYPE_NONLINEAR = 2,

	VULKAN_RESOURCE_TYPE_ENUM_FORCE32 = 0x7FFFFFFF,
} Vulkan_ResourceType;

typedef enum Vulkan_PassType_t
{
	VULKAN_PASS_TYPE_NONE = 0,
	VULKAN_PASS_TYPE_GRAPHICS,
	VULKAN_PASS_TYPE_COMPUTE,
	VULKAN_PASS_TYPE_RAYTRACE,
	VULKAN_PASS_TYPE_COPY,
	VULKAN_PASS_TYPE_ACCELERATION_STRUCTURE,

	VULKAN_PASS_TYPE_ENUM_MAX,
	VULKAN_PASS_TYPE_ENUM_FORCE32 = 0x7FFFFFFF,
} Vulkan_PassType;

typedef struct Vulkan_MemoryBlock_t
{
	VkDeviceMemory memory;
	VkDeviceSize size;
	uint8_t *mapped_ptr;
	uint32_t memory_type;
	uint32_t map_count;
	uint32_t heap;
} Vulkan_MemoryBlock;

typedef struct Vulkan_MemoryHeap_t
{
	Opal_Heap heap;
	Opal_PoolHandle block;
	uint16_t *granularity_pages;
	uint32_t next_heap;
} Vulkan_MemoryHeap;

typedef struct Vulkan_Allocator_t
{
	Vulkan_MemoryHeap *heaps;
	uint32_t num_heaps;

	Opal_Pool blocks;

	uint32_t first_heap[VK_MAX_MEMORY_TYPES];
	uint32_t last_used_heap[VK_MAX_MEMORY_TYPES];

	uint32_t heap_size;
	uint32_t max_heaps;
	uint32_t max_heap_allocations;
	uint32_t buffer_image_granularity;
} Vulkan_Allocator;

typedef struct Vulkan_AllocationDesc_t
{
	VkDeviceSize size;
	VkDeviceSize alignment;
	uint32_t memory_type_bits;
	uint32_t required_flags;
	uint32_t preferred_flags;
	uint32_t not_preferred_flags;
	Vulkan_ResourceType resource_type;
	Opal_AllocationHint hint;
	VkBool32 prefers_dedicated;
	VkBool32 requires_dedicated;
} Vulkan_AllocationDesc;

typedef struct Vulkan_Allocation_t
{
	VkDeviceMemory memory;
	uint32_t offset;
	Opal_PoolHandle block;
	Opal_NodeIndex heap_metadata;
} Vulkan_Allocation;

typedef struct Vulkan_DeviceEnginesInfo_t
{
	uint32_t queue_families[OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX];
	uint32_t queue_counts[OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX];
} Vulkan_DeviceEnginesInfo;

typedef struct Vulkan_Instance_t
{
	Opal_InstanceTable *vtbl;
	Opal_InstanceCallbacks callbacks;
	VkDebugUtilsMessengerEXT debug_messenger;
	// TODO: add head for Vulkan_Device intrusive list
	uint32_t heap_size;
	uint32_t max_heap_allocations;
	uint32_t max_heaps;
	uint32_t flags;
	VkInstance instance;
	Opal_Pool surfaces;
} Vulkan_Instance;

typedef struct Vulkan_Device_t
{
	Opal_DeviceTable *vtbl;
	Vulkan_Instance *instance;
	// TODO: add Vulkan_Device intrusive list head here, so Vulkan_Instance will be able to delete all of them
	VolkDeviceTable vk;
	VkPhysicalDevice physical_device;
	VkDevice device;
	VkBool32 lost;
	VkPhysicalDeviceRayTracingPipelinePropertiesKHR raytrace_properties;
	VkPhysicalDeviceDescriptorBufferPropertiesEXT descriptor_buffer_properties;
	uint32_t max_dynamic_uniform_buffers;
	uint32_t max_dynamic_storage_buffers;
	uint32_t max_dynamic_buffers;
	size_t max_descriptor_size;
	VkDeviceSize optimal_buffer_copy_offset_alignment;
	VkDeviceSize optimal_buffer_copy_row_pitch_alignment;
	VkPipelineStageFlags supported_pipeline_stages;
	Vulkan_DeviceEnginesInfo device_engines_info;
	Opal_Queue *queue_handles[OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX];
	Opal_Bump bump;
	Opal_Pool queues;
	Opal_Pool semaphores;
	Opal_Pool fences;
	Opal_Pool buffers;
	Opal_Pool images;
	Opal_Pool image_views;
	Opal_Pool samplers;
	Opal_Pool acceleration_structures;
	Opal_Pool shader_binding_tables;
	Opal_Pool command_allocators;
	Opal_Pool command_buffers;
	Opal_Pool shaders;
	Opal_Pool descriptor_heaps;
	Opal_Pool descriptor_set_layouts;
	Opal_Pool descriptor_sets;
	Opal_Pool pipeline_layouts;
	Opal_Pool graphics_pipelines;
	Opal_Pool compute_pipelines;
	Opal_Pool raytrace_pipelines;
	Opal_Pool swapchains;

#ifdef OPAL_HAS_VMA
	uint32_t use_vma;
	VmaAllocator vma_allocator;
#endif
	Vulkan_Allocator allocator;
} Vulkan_Device;

typedef struct Vulkan_Queue_t
{
	VkQueue queue;
	uint32_t family_index;
} Vulkan_Queue;

typedef struct Vulkan_Semaphore_t
{
	VkSemaphore semaphore;
} Vulkan_Semaphore;

typedef struct Vulkan_Fence_t
{
	VkEvent event;
} Vulkan_Fence;

typedef struct Vulkan_Buffer_t
{
	VkBuffer buffer;
	uint32_t map_count;
#ifdef OPAL_HAS_VMA
	VmaAllocation vma_allocation;
#endif
	Vulkan_Allocation allocation;
	VkDeviceAddress device_address;
	Opal_BufferUsageFlags usage;
} Vulkan_Buffer;

typedef struct Vulkan_Image_t
{
	VkImage image;
	uint32_t width;
	uint32_t height;
	uint32_t depth;
	uint32_t mip_count;
	uint32_t layer_count;
#ifdef OPAL_HAS_VMA
	VmaAllocation vma_allocation;
#endif
	Vulkan_Allocation allocation;
	VkImageType type;
	VkImageAspectFlagBits aspect_mask;
	Opal_TextureUsageFlags usage;
	Opal_TextureFormat format;
	VkBool32 swapchain_image;
} Vulkan_Image;

typedef struct Vulkan_ImageView_t
{
	VkImageView image_view;
	uint32_t width;
	uint32_t height;
	uint32_t layer_count;
	VkImageAspectFlagBits aspect_mask;
	Opal_TextureFormat format;
	VkBool32 swapchain_image;
} Vulkan_ImageView;

typedef struct Vulkan_Sampler_t
{
	VkSampler sampler;
} Vulkan_Sampler;

typedef struct Vulkan_AccelerationStructure_t
{
	VkBuffer buffer;
#ifdef OPAL_HAS_VMA
	VmaAllocation vma_allocation;
#endif
	Vulkan_Allocation allocation;
	VkAccelerationStructureKHR acceleration_structure;
	VkDeviceAddress device_address;
} Vulkan_AccelerationStructure;

typedef struct Vulkan_ShaderBindingTable_t
{
	VkDeviceAddress raygen_entry;
	VkDeviceAddress miss_entry;
	VkDeviceAddress intersection_entry;
	VkBuffer buffer;
	VkDeviceAddress device_address;
	uint64_t buffer_size;
	void *buffer_ptr;
	uint32_t num_raygen_handles;
	uint32_t num_miss_handles;
	uint32_t num_intersection_handles;
	Opal_RaytracePipeline pipeline;
#ifdef OPAL_HAS_VMA
	VmaAllocation vma_allocation;
#endif
	Vulkan_Allocation allocation;
} Vulkan_ShaderBindingTable;

typedef struct Vulkan_CommandAllocator_t
{
	VkCommandPool pool;
} Vulkan_CommandAllocator;

typedef struct Vulkan_CommandBuffer_t
{
	VkCommandBuffer command_buffer;
	Opal_PipelineLayout pipeline_layout;
	VkDeviceAddress raygen_entry;
	VkDeviceAddress miss_entry;
	VkDeviceAddress intersection_entry;
	Vulkan_PassType pass;
	Opal_CommandAllocator command_allocator;
} Vulkan_CommandBuffer;

typedef struct Vulkan_Shader_t
{
	VkShaderModule shader;
} Vulkan_Shader;

typedef struct Vulkan_DescriptorHeap_t
{
	VkBuffer buffer;
	VkBufferUsageFlags usage;
	uint8_t *buffer_ptr;
	Opal_Heap heap;
#ifdef OPAL_HAS_VMA
	VmaAllocation vma_allocation;
#endif
	Vulkan_Allocation allocation;
	VkDeviceAddress device_address;
} Vulkan_DescriptorHeap;

typedef struct Vulkan_DescriptorSetLayout_t
{
	VkDescriptorSetLayout layout;
	uint32_t num_blocks;
	uint32_t num_entries;
	VkDescriptorSetLayoutBinding *entries;
	VkDeviceSize *offsets;
	Opal_DescriptorSetLayoutCreationFlags flags;
} Vulkan_DescriptorSetLayout;

typedef struct Vulkan_DescriptorSet_t
{
	VkDescriptorSet set;
	Opal_DescriptorSetLayout layout;
	Opal_DescriptorHeap heap;
	Opal_HeapAllocation allocation;
	Opal_DescriptorSetEntry *dynamic_entries;
} Vulkan_DescriptorSet;

typedef struct Vulkan_PipelineLayout_t
{
	VkPipelineLayout layout;
	uint32_t dynamic_set_index;
} Vulkan_PipelineLayout;

typedef struct Vulkan_GraphicsPipeline_t
{
	VkPipeline pipeline;
} Vulkan_GraphicsPipeline;

typedef struct Vulkan_ComputePipeline_t
{
	VkPipeline pipeline;
} Vulkan_ComputePipeline;

typedef struct Vulkan_RaytracePipeline_t
{
	VkPipeline pipeline;
	uint32_t num_raygen_handles;
	uint32_t num_miss_handles;
	uint32_t num_intersection_handles;
	void *shader_handles;
} Vulkan_RaytracePipeline;

typedef struct Vulkan_Surface_t
{
	VkSurfaceKHR surface;
} Vulkan_Surface;

typedef struct Vulkan_Swapchain_t
{
	VkSwapchainKHR swapchain;
	Opal_Queue present_queue;
	Opal_Texture *textures;
	Opal_TextureView *texture_views;
	VkSemaphore *acquire_semaphores;
	VkSemaphore *present_semaphores;
	uint32_t num_images;
	uint32_t current_image;
	uint32_t current_semaphore;
} Vulkan_Swapchain;

Opal_Result vulkan_deviceInitialize(Vulkan_Device *device_ptr, Vulkan_Instance *instance_ptr, VkPhysicalDevice physical_device, VkDevice device);

Opal_Result vulkan_helperCreateDevice(VkPhysicalDevice physical_device, Vulkan_DeviceEnginesInfo *info, VkDevice *device);
Opal_Result vulkan_helperFillDeviceInfo(VkPhysicalDevice device, Opal_DeviceInfo *info);
Opal_Result vulkan_helperFillDeviceEnginesInfo(VkPhysicalDevice physical_device, Vulkan_DeviceEnginesInfo *info);
Opal_Result vulkan_helperFindBestMemoryType(const VkPhysicalDeviceMemoryProperties *memory_properties, uint32_t memory_type_mask, uint32_t required_flags, uint32_t preferred_flags, uint32_t not_preferred_flags, uint32_t *memory_type);

VkImageCreateFlags vulkan_helperToImageCreateFlags(const Opal_TextureDesc *desc);
VkImageType vulkan_helperToImageType(Opal_TextureType type);
VkImageViewType vulkan_helperToImageViewType(Opal_TextureViewType type);

VkPresentModeKHR vulkan_helperToPresentMode(Opal_PresentMode mode);
Opal_PresentMode vulkan_helperFromPresentMode(VkPresentModeKHR mode);
VkColorSpaceKHR vulkan_helperToColorSpace(Opal_ColorSpace color_space);
Opal_ColorSpace vulkan_helperFromColorSpace(VkColorSpaceKHR color_space);

VkFormat vulkan_helperToImageFormat(Opal_TextureFormat format);
Opal_TextureFormat vulkan_helperFromImageFormat(VkFormat format);
VkFormat vulkan_helperToVertexFormat(Opal_VertexFormat format);
VkIndexType vulkan_helperToIndexType(Opal_IndexFormat format);

VkSampleCountFlagBits vulkan_helperToSamples(Opal_Samples samples);
VkImageAspectFlags vulkan_helperToImageAspectMask(Opal_TextureFormat format);
VkImageAspectFlags vulkan_helperToImagePlaneAspectMask(Opal_TextureFormat format, uint32_t base_plane, uint32_t plane_count);

VkFilter vulkan_helperToFilter(Opal_SamplerFilterMode mode);
VkSamplerMipmapMode vulkan_helperToSamplerMipmapMode(Opal_SamplerFilterMode mode);
VkSamplerAddressMode vulkan_helperToSamplerAddressMode(Opal_SamplerAddressMode mode);

VkGeometryTypeKHR vulkan_helperToAccelerationStructureGeometryType(Opal_AccelerationStructureGeometryType type);
VkGeometryFlagsKHR vulkan_helperToAccelerationStructureGeometryFlags(Opal_AccelerationStructureGeometryFlags flags);
VkGeometryInstanceFlagsKHR vulkan_helperToAccelerationStructureGeometryInstanceFlags(Opal_AccelerationStructureInstanceFlags flags);
VkAccelerationStructureTypeKHR vulkan_helperToAccelerationStructureType(Opal_AccelerationStructureType type);
VkBuildAccelerationStructureFlagBitsKHR vulkan_helperToAccelerationStructureBuildFlags(Opal_AccelerationStructureBuildFlags flags);
VkBuildAccelerationStructureModeKHR vulkan_helperToAccelerationStructureBuildMode(Opal_AccelerationStructureBuildMode mode);
VkCopyAccelerationStructureModeKHR vulkan_helperToAccelerationStructureCopyMode(Opal_AccelerationStructureCopyMode mode);

VkCompareOp vulkan_helperToCompareOp(Opal_CompareOp op);

VkDescriptorType vulkan_helperToDescriptorType(Opal_DescriptorType type);

VkShaderStageFlags vulkan_helperToShaderStageFlags(Opal_ShaderStage stage);
VkVertexInputRate vulkan_helperToVertexInputRate(Opal_VertexInputRate rate);
VkPrimitiveTopology vulkan_helperToPrimitiveTopology(Opal_PrimitiveType type);
uint32_t vulkan_helperToPatchControlPoints(Opal_PrimitiveType type);
VkCullModeFlags vulkan_helperToCullMode(Opal_CullMode mode);
VkFrontFace vulkan_helperToFrontFace(Opal_FrontFace face);
VkStencilOp vulkan_helperToStencilOp(Opal_StencilOp op);
VkBlendFactor vulkan_helperToBlendFactor(Opal_BlendFactor factor);
VkBlendOp vulkan_helperToBlendOp(Opal_BlendOp op);
VkAttachmentLoadOp vulkan_helperToLoadOp(Opal_LoadOp op);
VkAttachmentStoreOp vulkan_helperToStoreOp(Opal_StoreOp op);

VkPipelineStageFlags vulkan_helperToPipelineWaitStages(Opal_BarrierStageFlags stages);
VkPipelineStageFlags vulkan_helperToPipelineBlockStages(Opal_BarrierStageFlags stages);

VkBufferUsageFlags vulkan_helperToBufferUsage(Opal_BufferUsageFlags usage);
VkAccessFlags vulkan_helperToBufferWaitAccessMask(Opal_BufferUsageFlags usage, Opal_BufferState state, VkPipelineStageFlags stages);
VkAccessFlags vulkan_helperToBufferBlockAccessMask(Opal_BufferUsageFlags usage, Opal_BufferState state, VkPipelineStageFlags stages);

VkImageUsageFlags vulkan_helperToImageUsage(Opal_TextureUsageFlags usage, Opal_TextureFormat format);
VkPipelineStageFlags vulkan_helperToImageWaitStages(Opal_TextureState state, Opal_TextureFormat format, VkBool32 swapchain_image);
VkPipelineStageFlags vulkan_helperToImageBlockStages(Opal_TextureState state, Opal_TextureFormat format);
VkAccessFlags vulkan_helperToImageWaitAccessMask(Opal_TextureUsageFlags usage, Opal_TextureState state, Opal_TextureFormat format, VkPipelineStageFlags stages);
VkAccessFlags vulkan_helperToImageBlockAccessMask(Opal_TextureUsageFlags usage, Opal_TextureState state, Opal_TextureFormat format, VkPipelineStageFlags stages);
VkImageLayout vulkan_helperToImageLayout(Opal_TextureUsageFlags usage, Opal_TextureState state, Opal_TextureFormat format);

const char *vulkan_platformGetSurfaceExtension();
Opal_Result vulkan_platformCreateSurface(VkInstance instance, void *handle, VkSurfaceKHR *surface);

Opal_Result vulkan_allocatorInitialize(Vulkan_Device *device, uint32_t heap_size, uint32_t max_heap_allocations, uint32_t max_heaps, uint32_t buffer_image_granularity);
Opal_Result vulkan_allocatorShutdown(Vulkan_Device *device);
Opal_Result vulkan_allocatorAllocateMemory(Vulkan_Device *device, const Vulkan_AllocationDesc *desc, uint32_t memory_type, uint32_t dedicated, Vulkan_Allocation *allocation);
Opal_Result vulkan_allocatorMapMemory(Vulkan_Device *device, Vulkan_Allocation allocation, void **ptr);
Opal_Result vulkan_allocatorUnmapMemory(Vulkan_Device *device, Vulkan_Allocation allocation);
Opal_Result vulkan_allocatorFreeMemory(Vulkan_Device *device, Vulkan_Allocation allocation);
