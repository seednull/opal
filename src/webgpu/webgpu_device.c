#include "webgpu_internal.h"
#include "common/intrinsics.h"

#include <emscripten.h>

#include <assert.h>
#include <stdlib.h>
#include <string.h>

/*
 */
typedef struct WebGPU_QueueSubmitRequest_t
{
	Opal_Device device;
	Opal_Queue queue;
} WebGPU_QueueSubmitRequest;

/*
 */
static Opal_Result webgpu_deviceDestroySwapchain(Opal_Device this, Opal_Swapchain swapchain);
static void webgpu_destroyTextureView(WebGPU_TextureView *texture_view_ptr);

/*
 */
static void webgpu_deviceOnSubmittedWorkDoneCallback(WGPUQueueWorkDoneStatus status, void *user_data)
{
	assert(user_data);

	WebGPU_QueueSubmitRequest *submit_info = (WebGPU_QueueSubmitRequest *)user_data;
	WebGPU_Device *device_ptr = (WebGPU_Device *)submit_info->device;
	assert(device_ptr);

	WebGPU_Queue *queue_ptr = (WebGPU_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)submit_info->queue);
	assert(queue_ptr);

	uint32_t num_signal_semaphores = 0;
	opal_ringRead(&queue_ptr->submit_ring, &num_signal_semaphores, sizeof(uint32_t));

	uint32_t num_signal_swapchains = 0;
	opal_ringRead(&queue_ptr->submit_ring, &num_signal_swapchains, sizeof(uint32_t));

	opal_bumpReset(&device_ptr->bump);
	uint32_t semaphores_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(Opal_Semaphore) * num_signal_semaphores);
	uint32_t semaphores_values_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(uint64_t) * num_signal_semaphores);
	uint32_t swapchains_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(Opal_Swapchain) * num_signal_swapchains);
	uint32_t swapchains_values_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(uint64_t) * num_signal_swapchains);

	Opal_Semaphore *signal_semaphores = (Opal_Semaphore *)(device_ptr->bump.data + semaphores_offset);
	uint64_t *signal_semaphores_values = (uint64_t *)(device_ptr->bump.data + semaphores_values_offset);
	Opal_Swapchain *signal_swapchains = (Opal_Swapchain *)(device_ptr->bump.data + swapchains_offset);
	uint64_t *signal_swapchains_values = (uint64_t *)(device_ptr->bump.data + swapchains_values_offset);

	opal_ringRead(&queue_ptr->submit_ring, signal_semaphores, sizeof(Opal_Semaphore) * num_signal_semaphores);
	opal_ringRead(&queue_ptr->submit_ring, signal_semaphores_values, sizeof(uint64_t) * num_signal_semaphores);
	opal_ringRead(&queue_ptr->submit_ring, signal_swapchains, sizeof(Opal_Swapchain) * num_signal_swapchains);
	opal_ringRead(&queue_ptr->submit_ring, signal_swapchains_values, sizeof(uint64_t) * num_signal_swapchains);

	if (device_ptr->lost || status == WGPUQueueWorkDoneStatus_DeviceLost)
	{
		device_ptr->lost = 1;
		return;
	}

	if (status != WGPUQueueWorkDoneStatus_Success)
		return;

	for (uint32_t i = 0; i < num_signal_semaphores; ++i)
	{
		WebGPU_Semaphore *semaphore_ptr = (WebGPU_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)signal_semaphores[i]);
		assert(semaphore_ptr);
		assert(semaphore_ptr->value <= signal_semaphores_values[i]);

		semaphore_ptr->value = signal_semaphores_values[i];
	}

	for (uint32_t i = 0; i < num_signal_swapchains; ++i)
	{
		WebGPU_Swapchain *swapchain_ptr = (WebGPU_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)signal_swapchains[i]);
		assert(swapchain_ptr);
		assert(swapchain_ptr->semaphore_value <= signal_swapchains_values[i]);

		swapchain_ptr->semaphore_value = signal_swapchains_values[i];
	}
}

static void webgpu_deviceOnBufferMapCallback(WGPUBufferMapAsyncStatus status, void *userdata)
{

}

static void webgpu_releaseSwapchainTexture(WebGPU_Device *device_ptr, WebGPU_Swapchain *swapchain_ptr)
{
	assert(device_ptr);
	assert(swapchain_ptr);

	if (swapchain_ptr->current_texture_view != OPAL_NULL_HANDLE)
	{
		Opal_PoolHandle handle = (Opal_PoolHandle)swapchain_ptr->current_texture_view;

		WebGPU_TextureView *texture_view_ptr = (WebGPU_TextureView *)opal_poolGetElement(&device_ptr->texture_views, handle);
		assert(texture_view_ptr);

		webgpu_destroyTextureView(texture_view_ptr);
		opal_poolRemoveElement(&device_ptr->texture_views, handle);
		swapchain_ptr->current_texture_view = OPAL_NULL_HANDLE;
	}

	if (swapchain_ptr->current_texture != OPAL_NULL_HANDLE)
	{
		Opal_PoolHandle handle = (Opal_PoolHandle)swapchain_ptr->current_texture;

		WebGPU_Texture *texture_ptr = (WebGPU_Texture *)opal_poolGetElement(&device_ptr->textures, handle);
		assert(texture_ptr);

		wgpuTextureRelease(texture_ptr->texture);
		opal_poolRemoveElement(&device_ptr->textures, handle);
		swapchain_ptr->current_texture = OPAL_NULL_HANDLE;
	}
}

/*
 */
static void webgpu_destroyQueue(WebGPU_Queue *queue_ptr)
{
	assert(queue_ptr);

	wgpuQueueRelease(queue_ptr->queue);

	opal_ringShutdown(&queue_ptr->submit_ring);
	free(queue_ptr->submit_info);
}

static void webgpu_destroyBuffer(WebGPU_Buffer *buffer_ptr)
{
	assert(buffer_ptr);

	if (buffer_ptr->map_count > 0)
		wgpuBufferUnmap(buffer_ptr->buffer);

	wgpuBufferDestroy(buffer_ptr->buffer);
	wgpuBufferRelease(buffer_ptr->buffer);
}

static void webgpu_destroyTexture(WebGPU_Texture *texture_ptr)
{
	assert(texture_ptr);

	wgpuTextureDestroy(texture_ptr->texture);
	wgpuTextureRelease(texture_ptr->texture);
}

static void webgpu_destroyTextureView(WebGPU_TextureView *texture_view_ptr)
{
	assert(texture_view_ptr);

	wgpuTextureViewRelease(texture_view_ptr->texture_view);
}

static void webgpu_destroySampler(WebGPU_Sampler *sampler_ptr)
{
	assert(sampler_ptr);

	wgpuSamplerRelease(sampler_ptr->sampler);
}

static void webgpu_destroyCommandBuffer(WebGPU_CommandBuffer *buffer_ptr)
{
	assert(buffer_ptr);

	if (buffer_ptr->command_encoder)
		wgpuCommandEncoderRelease(buffer_ptr->command_encoder);

	if (buffer_ptr->render_pass_encoder)
		wgpuRenderPassEncoderRelease(buffer_ptr->render_pass_encoder);

	if (buffer_ptr->compute_pass_encoder)
		wgpuComputePassEncoderRelease(buffer_ptr->compute_pass_encoder);

	if (buffer_ptr->command_buffer)
		wgpuCommandBufferRelease(buffer_ptr->command_buffer);
}

static void webgpu_destroyShader(WebGPU_Shader *shader_ptr)
{
	assert(shader_ptr);

	wgpuShaderModuleRelease(shader_ptr->shader);
}

static void webgpu_destroyDescriptorSetLayout(WebGPU_DescriptorSetLayout *layout_ptr)
{
	assert(layout_ptr);

	free(layout_ptr->bindings);
	wgpuBindGroupLayoutRelease(layout_ptr->layout);
}

static void webgpu_destroyDescriptorSet(WebGPU_DescriptorSet *descriptor_set_ptr)
{
	assert(descriptor_set_ptr);

	wgpuBindGroupRelease(descriptor_set_ptr->group);
}

static void webgpu_destroyPipelineLayout(WebGPU_PipelineLayout *layout_ptr)
{
	assert(layout_ptr);

	wgpuPipelineLayoutRelease(layout_ptr->layout);
}

static void webgpu_destroyGraphicsPipeline(WebGPU_GraphicsPipeline *pipeline_ptr)
{
	assert(pipeline_ptr);

	wgpuRenderPipelineRelease(pipeline_ptr->pipeline);
}

static void webgpu_destroyComputePipeline(WebGPU_ComputePipeline *pipeline_ptr)
{
	assert(pipeline_ptr);

	wgpuComputePipelineRelease(pipeline_ptr->pipeline);
}

static void webgpu_destroySwapchain(WebGPU_Device *device_ptr, WebGPU_Swapchain *swapchain_ptr)
{
	assert(swapchain_ptr);

	webgpu_releaseSwapchainTexture(device_ptr, swapchain_ptr);
	wgpuSwapChainRelease(swapchain_ptr->swapchain);
}

/*
 */
static Opal_Result webgpu_deviceGetInfo(Opal_Device this, Opal_DeviceInfo *info)
{
	assert(this);
	assert(info);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	return webgpu_helperFillDeviceInfo(device_ptr->adapter, info);
}

static Opal_Result webgpu_deviceGetQueue(Opal_Device this, Opal_DeviceEngineType engine_type, uint32_t index, Opal_Queue *queue)
{
	assert(this);
	assert(queue);
	assert(engine_type < OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX);

	if (index != 0)
		return OPAL_INVALID_QUEUE_INDEX;

	if (engine_type != OPAL_DEVICE_ENGINE_TYPE_MAIN)
		return OPAL_INVALID_QUEUE_TYPE;

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;

	*queue = device_ptr->queue;
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceGetAccelerationStructurePrebuildInfo(Opal_Device this, const Opal_AccelerationStructureBuildDesc *desc, Opal_AccelerationStructurePrebuildInfo *info)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(desc);
	OPAL_UNUSED(info);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceGetBufferTextureLayout(Opal_Device this, Opal_TextureFormat format, uint32_t plane, Opal_Extent3D size, uint32_t layer_count, Opal_BufferTextureLayout *layout)
{
	OPAL_UNUSED(this);
	assert(layout);
	assert(size.width > 0);
	assert(size.height > 0);
	assert(size.depth > 0);
	assert(layer_count > 0);
	assert(size.depth == 1 || layer_count == 1);

	if (format == OPAL_TEXTURE_FORMAT_D24_UNORM_S8_UINT && plane == OPAL_TEXTURE_PLANE_DEPTH)
		return OPAL_TEXTURE_FORMAT_NOT_SUPPORTED;

	Opal_FormatBlock block = opal_formatGetBlock(opal_formatToPlaneCopyFormat(format, plane));
	if (block.size == 0)
		return OPAL_TEXTURE_FORMAT_NOT_SUPPORTED;

	uint32_t depth_stencil = (format >= OPAL_TEXTURE_FORMAT_DEPTH_STENCIL_BEGIN && format <= OPAL_TEXTURE_FORMAT_DEPTH_STENCIL_END);

	uint32_t num_columns = (size.width + block.width - 1) / block.width;
	uint32_t num_rows = (size.height + block.height - 1) / block.height;

	layout->offset_alignment = depth_stencil ? WEBGPU_DEPTH_STENCIL_OFFSET_ALIGNMENT : block.size;
	layout->row_size = alignUp(num_columns * block.size, WEBGPU_BYTES_PER_ROW_ALIGNMENT);
	layout->num_rows = num_rows;
	layout->slice_size = (uint64_t)layout->row_size * num_rows;
	layout->size = layout->slice_size * size.depth * layer_count;

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceGetSupportedSurfaceFormats(Opal_Device this, Opal_Surface surface, uint32_t *num_formats, Opal_SurfaceFormat *formats)
{
	assert(this);
	assert(surface);
	assert(num_formats);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_Instance *instance_ptr = device_ptr->instance;
	WebGPU_Surface *surface_ptr = (WebGPU_Surface *)opal_poolGetElement(&instance_ptr->surfaces, (Opal_PoolHandle)surface);
	assert(surface_ptr);

	WGPUAdapter webgpu_adapter = device_ptr->adapter;
	WGPUDevice webgpu_device = device_ptr->device;
	WGPUSurface webgpu_surface = surface_ptr->surface;

	WGPUSurfaceCapabilities capabilities = {0};
	wgpuSurfaceGetCapabilities(webgpu_surface, webgpu_adapter, &capabilities);

	*num_formats = (uint32_t)capabilities.formatCount;

	if (formats)
	{
		for (uint32_t i = 0; i < (uint32_t)capabilities.formatCount; ++i)
		{
			formats[i].texture_format = webgpu_helperFromTextureFormat(capabilities.formats[i]);
			formats[i].color_space = OPAL_COLOR_SPACE_SRGB;
		}
	}

	wgpuSurfaceCapabilitiesFreeMembers(capabilities);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceGetSupportedPresentModes(Opal_Device this, Opal_Surface surface, uint32_t *num_present_modes, Opal_PresentMode *present_modes)
{
	assert(this);
	assert(surface);
	assert(num_present_modes);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_Instance *instance_ptr = device_ptr->instance;
	WebGPU_Surface *surface_ptr = (WebGPU_Surface *)opal_poolGetElement(&instance_ptr->surfaces, (Opal_PoolHandle)surface);
	assert(surface_ptr);

	WGPUAdapter webgpu_adapter = device_ptr->adapter;
	WGPUDevice webgpu_device = device_ptr->device;
	WGPUSurface webgpu_surface = surface_ptr->surface;

	WGPUSurfaceCapabilities capabilities = {0};
	wgpuSurfaceGetCapabilities(webgpu_surface, webgpu_adapter, &capabilities);

	*num_present_modes = (uint32_t)capabilities.presentModeCount;

	if (present_modes)
	{
		for (uint32_t i = 0; i < (uint32_t)capabilities.presentModeCount; ++i)
		{
			present_modes[i] = webgpu_helperFromPresentMode(capabilities.presentModes[i]);
		}
	}

	wgpuSurfaceCapabilitiesFreeMembers(capabilities);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceGetPreferredSurfaceFormat(Opal_Device this, Opal_Surface surface, Opal_SurfaceFormat *format)
{
	assert(this);
	assert(surface);
	assert(format);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_Instance *instance_ptr = device_ptr->instance;
	WebGPU_Surface *surface_ptr = (WebGPU_Surface *)opal_poolGetElement(&instance_ptr->surfaces, (Opal_PoolHandle)surface);
	assert(surface_ptr);

	WGPUAdapter webgpu_adapter = device_ptr->adapter;
	WGPUDevice webgpu_device = device_ptr->device;
	WGPUSurface webgpu_surface = surface_ptr->surface;

	WGPUSurfaceCapabilities capabilities = {0};
	wgpuSurfaceGetCapabilities(webgpu_surface, webgpu_adapter, &capabilities);

	if (capabilities.formatCount == 0)
	{
		wgpuSurfaceCapabilitiesFreeMembers(capabilities);
		return OPAL_SURFACE_NOT_DRAWABLE;
	}

	format->texture_format = webgpu_helperFromTextureFormat(capabilities.formats[0]);
	format->color_space = OPAL_COLOR_SPACE_SRGB;

	WGPUTextureFormat optimal_format = WGPUTextureFormat_BGRA8Unorm;

	for (uint32_t i = 0; i < (uint32_t)capabilities.formatCount; ++i)
	{
		if (capabilities.formats[i] == optimal_format)
		{
			format->texture_format = webgpu_helperFromTextureFormat(optimal_format);
			break;
		}
	}

	wgpuSurfaceCapabilitiesFreeMembers(capabilities);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceGetPreferredSurfacePresentMode(Opal_Device this, Opal_Surface surface, Opal_PresentMode *present_mode)
{
	assert(this);
	assert(surface);
	assert(present_mode);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_Instance *instance_ptr = device_ptr->instance;
	WebGPU_Surface *surface_ptr = (WebGPU_Surface *)opal_poolGetElement(&instance_ptr->surfaces, (Opal_PoolHandle)surface);
	assert(surface_ptr);

	WGPUAdapter webgpu_adapter = device_ptr->adapter;
	WGPUDevice webgpu_device = device_ptr->device;
	WGPUSurface webgpu_surface = surface_ptr->surface;

	WGPUSurfaceCapabilities capabilities = {0};
	wgpuSurfaceGetCapabilities(webgpu_surface, webgpu_adapter, &capabilities);

	if (capabilities.presentModeCount == 0)
	{
		wgpuSurfaceCapabilitiesFreeMembers(capabilities);
		return OPAL_SURFACE_NOT_PRESENTABLE;
	}

	*present_mode = webgpu_helperFromPresentMode(capabilities.presentModes[0]);

	// TODO: it's probably a good idea to search for mailbox for high performance device,
	//       but for low power device fifo will drain less battery by adding latency
	WGPUPresentMode optimal_present_mode = WGPUPresentMode_Mailbox;

	for (uint32_t i = 0; i < (uint32_t)capabilities.presentModeCount; ++i)
	{
		if (capabilities.presentModes[i] == optimal_present_mode)
		{
			*present_mode = webgpu_helperFromPresentMode(optimal_present_mode);
			break;
		}
	}

	wgpuSurfaceCapabilitiesFreeMembers(capabilities);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateSemaphore(Opal_Device this, const Opal_SemaphoreDesc *desc, Opal_Semaphore *semaphore)
{
	assert(this);
	assert(desc);
	assert(semaphore);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WebGPU_Semaphore result = {0};
	result.value = desc->initial_value;

	*semaphore = (Opal_Semaphore)opal_poolAddElement(&device_ptr->semaphores, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateFence(Opal_Device this, Opal_Fence *fence)
{
	assert(this);
	assert(fence);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WebGPU_Fence result = {0};

	*fence = (Opal_Fence)opal_poolAddElement(&device_ptr->fences, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateBuffer(Opal_Device this, const Opal_BufferDesc *desc, Opal_Buffer *buffer)
{
	assert(this);
	assert(desc);
	assert(buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	if ((desc->usage & OPAL_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT) != 0)
		return OPAL_BUFFER_USAGE_NOT_SUPPORTED;

	WGPUDevice webgpu_device = device_ptr->device;

	WGPUBufferDescriptor buffer_info = {0};
	buffer_info.usage = webgpu_helperToBufferUsage(desc->usage, desc->memory_type);
	buffer_info.size = desc->size;

	WGPUBuffer webgpu_buffer = wgpuDeviceCreateBuffer(webgpu_device, &buffer_info);
	if (webgpu_buffer == NULL)
		return OPAL_WEBGPU_ERROR;

	WebGPU_Buffer result = {0};
	result.buffer = webgpu_buffer;
	result.size = desc->size;

	if (buffer_info.usage & WGPUBufferUsage_MapWrite)
		result.map_flags |= WGPUMapMode_Write;

	if (buffer_info.usage & WGPUBufferUsage_MapRead)
		result.map_flags |= WGPUMapMode_Read;

	*buffer = (Opal_Buffer)opal_poolAddElement(&device_ptr->buffers, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateTexture(Opal_Device this, const Opal_TextureDesc *desc, Opal_Texture *texture)
{
	assert(this);
	assert(desc);
	assert(texture);
	assert(desc->type != OPAL_TEXTURE_TYPE_3D || desc->layer_count == 1);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	WGPUTextureFormat format = webgpu_helperToTextureFormat(desc->format);
	if (format == WGPUTextureFormat_Undefined && desc->format != OPAL_TEXTURE_FORMAT_UNDEFINED)
		return OPAL_TEXTURE_FORMAT_NOT_SUPPORTED;

	WGPUTextureDescriptor texture_info = {0};
	texture_info.usage = webgpu_helperToTextureUsage(desc->usage);
	texture_info.dimension = webgpu_helperToTextureDimension(desc->type);
	texture_info.size.width = desc->width;
	texture_info.size.height = desc->height;
	texture_info.size.depthOrArrayLayers = (desc->type == OPAL_TEXTURE_TYPE_3D) ? desc->depth : desc->layer_count;
	texture_info.format = format;
	texture_info.mipLevelCount = desc->mip_count;
	texture_info.sampleCount = webgpu_helperToSampleCount(desc->samples);
	texture_info.viewFormatCount = 1;
	texture_info.viewFormats = &format;

	WGPUTexture webgpu_texture = wgpuDeviceCreateTexture(webgpu_device, &texture_info);
	if (webgpu_texture == NULL)
		return OPAL_WEBGPU_ERROR;

	WebGPU_Texture result = {0};
	result.texture = webgpu_texture;
	result.format = desc->format;
	result.dimension = texture_info.dimension;
	result.layer_count = desc->layer_count;
	result.swapchain_texture = 0;

	*texture = (Opal_Texture)opal_poolAddElement(&device_ptr->textures, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateTextureView(Opal_Device this, const Opal_TextureViewDesc *desc, Opal_TextureView *texture_view)
{
	assert(this);
	assert(desc);
	assert(texture_view);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_Texture *texture_ptr = (WebGPU_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)desc->texture);
	assert(texture_ptr);
	assert(texture_ptr->swapchain_texture == 0);

	WGPUTextureViewDescriptor texture_view_info = {0};
	texture_view_info.dimension = webgpu_helperToTextureViewDimension(desc->type);
	texture_view_info.baseMipLevel = desc->base_mip;
	texture_view_info.mipLevelCount = desc->mip_count;
	texture_view_info.baseArrayLayer = desc->base_layer;
	texture_view_info.arrayLayerCount = desc->layer_count;
	texture_view_info.aspect = webgpu_helperToTexturePlaneAspect(texture_ptr->format, desc->base_plane, desc->plane_count);

	WGPUTextureView webgpu_texture_view = wgpuTextureCreateView(texture_ptr->texture, &texture_view_info);
	if (webgpu_texture_view == NULL)
		return OPAL_WEBGPU_ERROR;

	WebGPU_TextureView result = {0};
	result.texture_view = webgpu_texture_view;
	result.aspect = texture_view_info.aspect;
	result.layer_count = desc->layer_count;
	result.plane_count = desc->plane_count;
	result.format = texture_ptr->format;
	result.swapchain_texture = 0;

	*texture_view = (Opal_TextureView)opal_poolAddElement(&device_ptr->texture_views, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateSampler(Opal_Device this, const Opal_SamplerDesc *desc, Opal_Sampler *sampler)
{
	assert(this);
	assert(desc);
	assert(sampler);
	assert(desc->max_anisotropy >= 1 && desc->max_anisotropy <= 16);
	assert(desc->max_anisotropy == 1 || (desc->min_filter == OPAL_SAMPLER_FILTER_MODE_LINEAR && desc->mag_filter == OPAL_SAMPLER_FILTER_MODE_LINEAR && desc->mip_filter == OPAL_SAMPLER_FILTER_MODE_LINEAR));

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	WGPUSamplerDescriptor sampler_info = {0};
	sampler_info.addressModeU = webgpu_helperToAddressMode(desc->address_mode_u);
	sampler_info.addressModeV = webgpu_helperToAddressMode(desc->address_mode_v);
	sampler_info.addressModeW = webgpu_helperToAddressMode(desc->address_mode_w);
	sampler_info.magFilter = webgpu_helperToFilterMode(desc->mag_filter);
	sampler_info.minFilter = webgpu_helperToFilterMode(desc->min_filter);
	sampler_info.mipmapFilter = webgpu_helperToMipmapFilterMode(desc->mip_filter);
	sampler_info.lodMinClamp = desc->min_lod;
	sampler_info.lodMaxClamp = desc->max_lod;
	if (desc->compare_enable)
		sampler_info.compare = webgpu_helperToCompareFunction(desc->compare_op);
	sampler_info.maxAnisotropy = (uint16_t)desc->max_anisotropy;

	WGPUSampler webgpu_sampler = wgpuDeviceCreateSampler(webgpu_device, &sampler_info);
	if (webgpu_sampler == NULL)
		return OPAL_WEBGPU_ERROR;

	WebGPU_Sampler result = {0};
	result.sampler = webgpu_sampler;

	*sampler = (Opal_Sampler)opal_poolAddElement(&device_ptr->samplers, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateAccelerationStructure(Opal_Device this, const Opal_AccelerationStructureDesc *desc, Opal_AccelerationStructure *acceleration_structure)
{
	OPAL_UNUSED(desc);
	OPAL_UNUSED(acceleration_structure);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCreateShaderBindingTable(Opal_Device this, Opal_RaytracePipeline pipeline, Opal_ShaderBindingTable *shader_binding_table)
{
	OPAL_UNUSED(pipeline);
	OPAL_UNUSED(shader_binding_table);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCreateCommandAllocator(Opal_Device this, Opal_Queue queue, Opal_CommandAllocator *command_allocator)
{
	OPAL_UNUSED(queue);
	OPAL_UNUSED(command_allocator);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;
	assert(queue == device_ptr->queue);

	WebGPU_CommandAllocator result = {0};
	
	*command_allocator = (Opal_CommandAllocator)opal_poolAddElement(&device_ptr->command_allocators, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateCommandBuffer(Opal_Device this, Opal_CommandAllocator command_allocator, Opal_CommandBuffer *command_buffer)
{
	assert(this);
	assert(command_allocator);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandAllocator *command_allocator_ptr = (WebGPU_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, (Opal_PoolHandle)command_allocator);
	assert(command_allocator_ptr);

	command_allocator_ptr->command_buffer_usage++;

	WebGPU_CommandBuffer result = {0};
	result.command_allocator = command_allocator;

	*command_buffer = (Opal_CommandBuffer)opal_poolAddElement(&device_ptr->command_buffers, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateShader(Opal_Device this, const Opal_ShaderDesc *desc, Opal_Shader *shader)
{
	assert(this);
	assert(desc);
	assert(shader);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	if (desc->type == OPAL_SHADER_SOURCE_TYPE_DXIL_BINARY || desc->type == OPAL_SHADER_SOURCE_TYPE_METALLIB_BINARY)
		return OPAL_SHADER_SOURCE_NOT_SUPPORTED;

	WGPUShaderModuleSPIRVDescriptor shader_spirv_info = {0};
	shader_spirv_info.chain.sType = WGPUSType_ShaderModuleSPIRVDescriptor;
	shader_spirv_info.code = desc->data;
	shader_spirv_info.codeSize = desc->size;

	WGPUShaderModuleWGSLDescriptor shader_wgsl_info = {0};
	shader_wgsl_info.chain.sType = WGPUSType_ShaderModuleWGSLDescriptor;
	shader_wgsl_info.code = (const char *)desc->data;

	WGPUShaderModuleDescriptor shader_info = {0};
	
	if (desc->type == OPAL_SHADER_SOURCE_TYPE_SPIRV_BINARY)
	{
		assert(desc->size % 4 == 0);
		shader_info.nextInChain = &shader_spirv_info.chain;
	}
	else if (desc->type == OPAL_SHADER_SOURCE_TYPE_WGSL_SOURCE)
	{
		assert(((const char *)desc->data)[desc->size - 1] == 0);
		shader_info.nextInChain = &shader_wgsl_info.chain;
	}

	assert(shader_info.nextInChain);

	WGPUShaderModule webgpu_shader = wgpuDeviceCreateShaderModule(webgpu_device, &shader_info);
	if (webgpu_shader == NULL)
		return OPAL_WEBGPU_ERROR;

	WebGPU_Shader result = {0};
	result.shader = webgpu_shader;

	*shader = (Opal_Shader)opal_poolAddElement(&device_ptr->shaders, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateDescriptorHeap(Opal_Device this, const Opal_DescriptorHeapDesc *desc, Opal_DescriptorHeap *descriptor_heap)
{
	OPAL_UNUSED(desc);
	OPAL_UNUSED(descriptor_heap);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_DescriptorHeap result = {0};
	result.resource_limit = desc->num_resource_descriptors;
	result.sampler_limit = desc->num_sampler_descriptors;
	
	*descriptor_heap = (Opal_DescriptorHeap)opal_poolAddElement(&device_ptr->descriptor_heaps, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateDescriptorSetLayout(Opal_Device this, const Opal_DescriptorSetLayoutDesc *desc, Opal_DescriptorSetLayout *descriptor_set_layout)
{
	assert(this);
	assert(desc);
	assert(desc->num_entries > 0);
	assert(desc->entries);
	assert(descriptor_set_layout);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	uint32_t dynamic = (desc->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0;

	uint32_t num_entries = desc->num_entries;
	const Opal_DescriptorSetLayoutEntry *entries = desc->entries;

	if (dynamic)
	{
		uint32_t num_uniform_buffers = 0;
		uint32_t num_storage_buffers = 0;

		for (uint32_t i = 0; i < num_entries; ++i)
		{
			Opal_DescriptorType type = entries[i].type;

			if (type == OPAL_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
				num_uniform_buffers++;
			else if (type == OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER || type == OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER_READONLY)
				num_storage_buffers++;
			else
				return OPAL_NOT_SUPPORTED;
		}

		if (num_uniform_buffers > device_ptr->limits.maxDynamicUniformBuffersPerPipelineLayout)
			return OPAL_NOT_SUPPORTED;

		if (num_storage_buffers > device_ptr->limits.maxDynamicStorageBuffersPerPipelineLayout)
			return OPAL_NOT_SUPPORTED;
	}

	WGPUBindGroupLayoutEntry *webgpu_bindings = NULL;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(WGPUBindGroupLayoutEntry) * num_entries);

	webgpu_bindings = (WGPUBindGroupLayoutEntry *)device_ptr->bump.data;
	memset(webgpu_bindings, 0, sizeof(WGPUBindGroupLayoutEntry) * num_entries);

	uint32_t num_resource_descriptors = 0;
	uint32_t num_sampler_descriptors = 0;

	for (uint32_t i = 0; i < num_entries; ++i)
	{
		webgpu_bindings[i].binding = entries[i].binding;
		webgpu_bindings[i].visibility = webgpu_helperToShaderStage(entries[i].visibility);

		Opal_DescriptorType type = entries[i].type;
		Opal_TextureFormat format = entries[i].texture_format;

		switch (type)
		{
			case OPAL_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER_READONLY:
			{
				webgpu_bindings[i].buffer.type = webgpu_helperToBindingBufferType(type);
				webgpu_bindings[i].buffer.hasDynamicOffset = dynamic;
				num_resource_descriptors++;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_1D:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_2D:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_2D_ARRAY:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_CUBE:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_CUBE_ARRAY:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_3D:
			{
				assert(format != OPAL_TEXTURE_FORMAT_UNDEFINED);

				webgpu_bindings[i].texture.sampleType = webgpu_helperToBindingSampleType(format);
				webgpu_bindings[i].texture.viewDimension = webgpu_helperToBindingViewDimension(type);
				num_resource_descriptors++;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_MULTISAMPLED_TEXTURE_2D:
			{
				assert(format != OPAL_TEXTURE_FORMAT_UNDEFINED);

				WGPUTextureSampleType sample_type = webgpu_helperToBindingSampleType(format);
				if (sample_type == WGPUTextureSampleType_Float)
					sample_type = WGPUTextureSampleType_UnfilterableFloat;

				webgpu_bindings[i].texture.sampleType = sample_type;
				webgpu_bindings[i].texture.viewDimension = WGPUTextureViewDimension_2D;
				webgpu_bindings[i].texture.multisampled = 1;
				num_resource_descriptors++;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_1D:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_2D:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_2D_ARRAY:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_3D:
			{
				assert(format != OPAL_TEXTURE_FORMAT_UNDEFINED);

				webgpu_bindings[i].storageTexture.access = WGPUStorageTextureAccess_ReadWrite;
				webgpu_bindings[i].storageTexture.format = webgpu_helperToTextureFormat(format);
				webgpu_bindings[i].storageTexture.viewDimension = webgpu_helperToBindingViewDimension(type);
				num_resource_descriptors++;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_SAMPLER:
			{
				webgpu_bindings[i].sampler.type = WGPUSamplerBindingType_Filtering;
				num_sampler_descriptors++;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_COMPARE_SAMPLER:
			{
				webgpu_bindings[i].sampler.type = WGPUSamplerBindingType_Comparison;
				num_sampler_descriptors++;
			}
			break;

			default:
				assert(false);
		}
	}

	WGPUBindGroupLayoutDescriptor layout_info = {0};
	layout_info.entryCount = num_entries;
	layout_info.entries = webgpu_bindings;
	
	WGPUBindGroupLayout webgpu_layout = wgpuDeviceCreateBindGroupLayout(webgpu_device, &layout_info);
	if (webgpu_layout == NULL)
		return OPAL_WEBGPU_ERROR;

	WebGPU_DescriptorSetLayoutBinding *layout_bindings = NULL;

	if (num_entries > 0)
		layout_bindings = (WebGPU_DescriptorSetLayoutBinding *)malloc(sizeof(WebGPU_DescriptorSetLayoutBinding) * num_entries);

	WebGPU_DescriptorSetLayout result = {0};
	result.layout = webgpu_layout;
	result.num_resource_descriptors = num_resource_descriptors;
	result.num_sampler_descriptors = num_sampler_descriptors;
	result.num_bindings = num_entries;
	result.bindings = layout_bindings;
	result.flags = desc->flags;

	for (uint32_t i = 0; i < num_entries; ++i)
	{
		Opal_DescriptorType type = entries[i].type;

		layout_bindings[i].binding = entries[i].binding;
		layout_bindings[i].type = type;
	}

	*descriptor_set_layout = (Opal_DescriptorSetLayout)opal_poolAddElement(&device_ptr->descriptor_set_layouts, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreatePipelineLayout(Opal_Device this, const Opal_PipelineLayoutDesc *desc, Opal_PipelineLayout *pipeline_layout)
{
	assert(this);
	assert(desc);
	assert(desc->num_descriptor_set_layouts == 0 || desc->descriptor_set_layouts);
	assert(pipeline_layout);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	uint32_t num_static_groups = desc->num_descriptor_set_layouts;
	uint32_t num_groups = num_static_groups;
	uint32_t dynamic_set_index = UINT32_MAX;

	if (desc->dynamic_descriptor_set_layout != OPAL_NULL_HANDLE)
		dynamic_set_index = num_groups++;

	WGPUBindGroupLayout *webgpu_layouts = NULL;

	if (num_groups > 0)
	{
		opal_bumpReset(&device_ptr->bump);
		opal_bumpAlloc(&device_ptr->bump, sizeof(WGPUBindGroupLayout) * num_groups);

		webgpu_layouts = (WGPUBindGroupLayout *)device_ptr->bump.data;
		memset(webgpu_layouts, 0, sizeof(WGPUBindGroupLayout) * num_groups);
	}

	for (uint32_t i = 0; i < num_static_groups; ++i)
	{
		Opal_DescriptorSetLayout layout = desc->descriptor_set_layouts[i];
		WebGPU_DescriptorSetLayout *layout_ptr = (WebGPU_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)layout);
		assert(layout_ptr);
		assert((layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) == 0);

		webgpu_layouts[i] = layout_ptr->layout;
	}

	if (desc->dynamic_descriptor_set_layout != OPAL_NULL_HANDLE)
	{
		assert(dynamic_set_index < num_groups);

		Opal_DescriptorSetLayout layout = desc->dynamic_descriptor_set_layout;
		WebGPU_DescriptorSetLayout *layout_ptr = (WebGPU_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)layout);
		assert(layout_ptr);
		assert((layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0);

		webgpu_layouts[dynamic_set_index] = layout_ptr->layout;
	}

	WGPUPipelineLayoutDescriptor layout_info = {0};
	layout_info.bindGroupLayoutCount = num_groups;
	layout_info.bindGroupLayouts = webgpu_layouts;

	WGPUPipelineLayout webgpu_pipeline_layout = wgpuDeviceCreatePipelineLayout(webgpu_device, &layout_info);
	if (webgpu_pipeline_layout == NULL)
		return OPAL_WEBGPU_ERROR;

	WebGPU_PipelineLayout result = {0};
	result.layout = webgpu_pipeline_layout;
	result.dynamic_set_index = dynamic_set_index;

	*pipeline_layout = (Opal_PipelineLayout)opal_poolAddElement(&device_ptr->pipeline_layouts, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateGraphicsPipeline(Opal_Device this, const Opal_GraphicsPipelineDesc *desc, Opal_GraphicsPipeline *pipeline)
{
	assert(this);
	assert(desc);
	assert(pipeline);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_PipelineLayout *layout_ptr = (WebGPU_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)desc->pipeline_layout);
	assert(layout_ptr);

	WebGPU_Shader *vertex_shader_ptr = (WebGPU_Shader *)opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->vertex_function.shader);
	assert(vertex_shader_ptr);

	WebGPU_Shader *fragment_shader_ptr = NULL;
	if (desc->fragment_function.shader != OPAL_NULL_HANDLE)
	{
		fragment_shader_ptr = (WebGPU_Shader *)opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->fragment_function.shader);
		assert(fragment_shader_ptr);
	}

	uint32_t num_vertex_streams = desc->num_vertex_streams;
	uint32_t num_total_vertex_attributes = 0;

	for (uint32_t i = 0; i < num_vertex_streams; ++i)
		num_total_vertex_attributes += desc->vertex_streams[i].num_vertex_attributes;

	opal_bumpReset(&device_ptr->bump);
	uint32_t buffers_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(WGPUVertexBufferLayout) * num_vertex_streams);
	uint32_t attributes_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(WGPUVertexAttribute) * num_total_vertex_attributes);

	WGPUVertexBufferLayout *vertex_buffers = (WGPUVertexBufferLayout *)(device_ptr->bump.data + buffers_offset);
	WGPUVertexAttribute *vertex_attributes = (WGPUVertexAttribute *)(device_ptr->bump.data + attributes_offset);

	uint32_t attribute_offset = 0;
	for (uint32_t i = 0; i < num_vertex_streams; ++i)
	{
		uint32_t num_vertex_attributes = desc->vertex_streams[i].num_vertex_attributes;
		const Opal_VertexAttribute *opal_vertex_attributes = desc->vertex_streams[i].attributes;

		vertex_buffers[i].arrayStride = desc->vertex_streams[i].stride;
		vertex_buffers[i].stepMode = webgpu_helperToVertexStepMode(desc->vertex_streams[i].rate);
		vertex_buffers[i].attributeCount = num_vertex_attributes;
		vertex_buffers[i].attributes = &vertex_attributes[attribute_offset];

		for (uint32_t j = 0; j < num_vertex_attributes; ++j)
		{
			vertex_attributes[attribute_offset].format = webgpu_helperToVertexFormat(opal_vertex_attributes[j].format);
			vertex_attributes[attribute_offset].offset = opal_vertex_attributes[j].offset;
			vertex_attributes[attribute_offset].shaderLocation = attribute_offset;
			attribute_offset++;
		}
	}

	WGPUDepthStencilState depthstencil_state = {0};

	if (desc->depth_stencil_attachment_format)
		depthstencil_state.format = webgpu_helperToTextureFormat(*desc->depth_stencil_attachment_format);

	if (desc->depth_enable)
	{
		depthstencil_state.depthWriteEnabled = desc->depth_write;
		depthstencil_state.depthCompare = webgpu_helperToCompareFunction(desc->depth_compare_op);
	}
	else
		depthstencil_state.depthCompare = WGPUCompareFunction_Always;

	if (desc->stencil_enable)
	{
		depthstencil_state.stencilFront.compare = webgpu_helperToCompareFunction(desc->stencil_front.compare_op);
		depthstencil_state.stencilFront.failOp = webgpu_helperToStencilOperation(desc->stencil_front.fail_op);
		depthstencil_state.stencilFront.depthFailOp = webgpu_helperToStencilOperation(desc->stencil_front.depth_fail_op);
		depthstencil_state.stencilFront.passOp = webgpu_helperToStencilOperation(desc->stencil_front.pass_op);

		depthstencil_state.stencilBack.compare = webgpu_helperToCompareFunction(desc->stencil_back.compare_op);
		depthstencil_state.stencilBack.failOp = webgpu_helperToStencilOperation(desc->stencil_back.fail_op);
		depthstencil_state.stencilBack.depthFailOp = webgpu_helperToStencilOperation(desc->stencil_back.depth_fail_op);
		depthstencil_state.stencilBack.passOp = webgpu_helperToStencilOperation(desc->stencil_back.pass_op);

		depthstencil_state.stencilReadMask = desc->stencil_read_mask;
		depthstencil_state.stencilWriteMask = desc->stencil_write_mask;
	}

	WGPUColorTargetState color_targets[8];
	memset(color_targets, 0, sizeof(color_targets));

	WGPUBlendState blend_states[8];
	memset(blend_states, 0, sizeof(blend_states));

	for (uint32_t i = 0; i < desc->num_color_attachments; ++i)
	{
		blend_states[i].color.operation = webgpu_helperToBlendOperation(desc->color_blend_states[i].color_op);
		blend_states[i].color.srcFactor = webgpu_helperToBlendFactor(desc->color_blend_states[i].src_color);
		blend_states[i].color.dstFactor = webgpu_helperToBlendFactor(desc->color_blend_states[i].dst_color);
		blend_states[i].alpha.operation = webgpu_helperToBlendOperation(desc->color_blend_states[i].alpha_op);
		blend_states[i].alpha.srcFactor = webgpu_helperToBlendFactor(desc->color_blend_states[i].src_alpha);
		blend_states[i].alpha.dstFactor = webgpu_helperToBlendFactor(desc->color_blend_states[i].dst_alpha);

		color_targets[i].format = webgpu_helperToTextureFormat(desc->color_attachment_formats[i]);
		color_targets[i].writeMask = WGPUColorWriteMask_All;

		if (desc->color_blend_states[i].enable)
			color_targets[i].blend = &blend_states[i];

	}

	WGPURenderPipelineDescriptor pipeline_info = {0};
	pipeline_info.layout = layout_ptr->layout;
	pipeline_info.vertex.module = vertex_shader_ptr->shader;
	pipeline_info.vertex.entryPoint = desc->vertex_function.name;
	pipeline_info.vertex.bufferCount = desc->num_vertex_streams;
	pipeline_info.vertex.buffers = vertex_buffers;

	WGPUFragmentState fragment_state = {0};
	if (fragment_shader_ptr)
	{
		fragment_state.module = fragment_shader_ptr->shader;
		fragment_state.entryPoint = desc->fragment_function.name;
		fragment_state.targetCount = desc->num_color_attachments;
		fragment_state.targets = color_targets;

		pipeline_info.fragment = &fragment_state;
	}

	pipeline_info.primitive.topology = webgpu_helperToPrimitiveTopology(desc->primitive_type);
	pipeline_info.primitive.frontFace = webgpu_helperToFrontFace(desc->front_face);
	pipeline_info.primitive.cullMode = webgpu_helperToCullMode(desc->cull_mode);

	if (desc->primitive_type == OPAL_PRIMITIVE_TYPE_LINE_STRIP || desc->primitive_type == OPAL_PRIMITIVE_TYPE_TRIANGLE_STRIP)
		pipeline_info.primitive.stripIndexFormat = webgpu_helperToIndexFormat(desc->strip_index_format);

	pipeline_info.multisample.count = webgpu_helperToSampleCount(desc->rasterization_samples);
	pipeline_info.multisample.mask = UINT32_MAX;

	if (desc->depth_stencil_attachment_format)
		pipeline_info.depthStencil = &depthstencil_state;

	WGPURenderPipeline webgpu_pipeline = wgpuDeviceCreateRenderPipeline(webgpu_device, &pipeline_info);
	if (webgpu_pipeline == NULL)
		return OPAL_WEBGPU_ERROR;

	WebGPU_GraphicsPipeline result = {0};
	result.pipeline = webgpu_pipeline;

	*pipeline = (Opal_GraphicsPipeline)opal_poolAddElement(&device_ptr->graphics_pipelines, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateMeshletPipeline(Opal_Device this, const Opal_MeshletPipelineDesc *desc, Opal_GraphicsPipeline *pipeline)
{
	OPAL_UNUSED(desc);
	OPAL_UNUSED(pipeline);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCreateComputePipeline(Opal_Device this, const Opal_ComputePipelineDesc *desc, Opal_ComputePipeline *pipeline)
{
	assert(this);
	assert(desc);
	assert(pipeline);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_PipelineLayout *layout_ptr = (WebGPU_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)desc->pipeline_layout);
	assert(layout_ptr);

	WebGPU_Shader *shader_ptr = (WebGPU_Shader *)opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->compute_function.shader);
	assert(shader_ptr);

	WGPUComputePipelineDescriptor pipeline_info = {0};
	pipeline_info.layout = layout_ptr->layout;
	pipeline_info.compute.module = shader_ptr->shader;
	pipeline_info.compute.entryPoint = desc->compute_function.name;

	WGPUComputePipeline webgpu_pipeline = wgpuDeviceCreateComputePipeline(webgpu_device, &pipeline_info);
	if (webgpu_pipeline == NULL)
		return OPAL_WEBGPU_ERROR;

	WebGPU_ComputePipeline result = {0};
	result.pipeline = webgpu_pipeline;

	*pipeline = (Opal_ComputePipeline)opal_poolAddElement(&device_ptr->compute_pipelines, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCreateRaytracePipeline(Opal_Device this, const Opal_RaytracePipelineDesc *desc, Opal_RaytracePipeline *pipeline)
{
	OPAL_UNUSED(desc);
	OPAL_UNUSED(pipeline);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCreateSwapchain(Opal_Device this, const Opal_SwapchainDesc *desc, Opal_Swapchain *swapchain)
{
	assert(this);
	assert(desc);
	assert(swapchain);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	if (desc->old_swapchain != OPAL_NULL_HANDLE)
		webgpu_deviceDestroySwapchain(this, desc->old_swapchain);

	static Opal_TextureFormat supported_formats[] =
	{
		OPAL_TEXTURE_FORMAT_BGRA8_UNORM,
		OPAL_TEXTURE_FORMAT_RGBA8_UNORM,
		OPAL_TEXTURE_FORMAT_RGBA16_SFLOAT
	};
	static uint32_t num_supported_formats = sizeof(supported_formats) / sizeof(Opal_TextureFormat);

	uint32_t format_supported = 0;
	for (uint32_t i = 0; i < num_supported_formats; ++i)
	{
		if (desc->format.texture_format == supported_formats[i])
		{
			format_supported = 1;
			break;
		}
	}

	if (format_supported == 0)
		return OPAL_SWAPCHAIN_FORMAT_NOT_SUPPORTED;

	if (desc->mode != OPAL_PRESENT_MODE_FIFO)
		return OPAL_SWAPCHAIN_PRESENT_MODE_NOT_SUPPORTED;

	if (desc->format.color_space != OPAL_COLOR_SPACE_SRGB)
		return OPAL_SWAPCHAIN_COLOR_SPACE_NOT_SUPPORTED;

	WebGPU_Instance *instance_ptr = device_ptr->instance;
	WebGPU_Surface *surface_ptr = (WebGPU_Surface *)opal_poolGetElement(&instance_ptr->surfaces, (Opal_PoolHandle)desc->surface);
	assert(surface_ptr);

	WGPUAdapter webgpu_adapter = device_ptr->adapter;
	WGPUDevice webgpu_device = device_ptr->device;
	WGPUSurface webgpu_surface = surface_ptr->surface;

	WGPUSwapChainDescriptor swapchain_info = {0};
	swapchain_info.usage = webgpu_helperToTextureUsage(desc->usage);
	swapchain_info.format = webgpu_helperToTextureFormat(desc->format.texture_format);
	swapchain_info.presentMode = webgpu_helperToPresentMode(desc->mode);

	WGPUSwapChain webgpu_swapchain = wgpuDeviceCreateSwapChain(webgpu_device, webgpu_surface, &swapchain_info);
	if (webgpu_swapchain == NULL)
		return OPAL_WEBGPU_ERROR;

	WebGPU_Swapchain result = {0};
	result.swapchain = webgpu_swapchain;
	result.format = desc->format.texture_format;
	result.current_texture = OPAL_NULL_HANDLE;
	result.current_texture_view = OPAL_NULL_HANDLE;

	*swapchain = (Opal_Swapchain)opal_poolAddElement(&device_ptr->swapchains, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroySemaphore(Opal_Device this, Opal_Semaphore semaphore)
{
	assert(this);
	assert(semaphore);

	Opal_PoolHandle handle = (Opal_PoolHandle)semaphore;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	opal_poolRemoveElement(&device_ptr->semaphores, handle);

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyFence(Opal_Device this, Opal_Fence fence)
{
	assert(this);
	assert(fence);

	Opal_PoolHandle handle = (Opal_PoolHandle)fence;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	opal_poolRemoveElement(&device_ptr->fences, handle);

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyBuffer(Opal_Device this, Opal_Buffer buffer)
{
	assert(this);
	assert(buffer);

	Opal_PoolHandle handle = (Opal_PoolHandle)buffer;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_Buffer *buffer_ptr = (WebGPU_Buffer *)opal_poolGetElement(&device_ptr->buffers, handle);
	assert(buffer_ptr);

	opal_poolRemoveElement(&device_ptr->buffers, handle);

	webgpu_destroyBuffer(buffer_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyTexture(Opal_Device this, Opal_Texture texture)
{
	assert(this);
	assert(texture);

	Opal_PoolHandle handle = (Opal_PoolHandle)texture;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_Texture *texture_ptr = (WebGPU_Texture *)opal_poolGetElement(&device_ptr->textures, handle);
	assert(texture_ptr);
	assert(texture_ptr->swapchain_texture == 0);

	opal_poolRemoveElement(&device_ptr->textures, handle);

	webgpu_destroyTexture(texture_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyTextureView(Opal_Device this, Opal_TextureView texture_view)
{
	assert(this);
	assert(texture_view);

	Opal_PoolHandle handle = (Opal_PoolHandle)texture_view;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_TextureView *texture_view_ptr = (WebGPU_TextureView *)opal_poolGetElement(&device_ptr->texture_views, handle);
	assert(texture_view_ptr);
	assert(texture_view_ptr->swapchain_texture == 0);

	opal_poolRemoveElement(&device_ptr->texture_views, handle);

	webgpu_destroyTextureView(texture_view_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroySampler(Opal_Device this, Opal_Sampler sampler)
{
	assert(this);
	assert(sampler);

	Opal_PoolHandle handle = (Opal_PoolHandle)sampler;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_Sampler *sampler_ptr = (WebGPU_Sampler *)opal_poolGetElement(&device_ptr->samplers, handle);
	assert(sampler_ptr);

	opal_poolRemoveElement(&device_ptr->samplers, handle);

	webgpu_destroySampler(sampler_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyAccelerationStructure(Opal_Device this, Opal_AccelerationStructure acceleration_structure)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(acceleration_structure);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceDestroyShaderBindingTable(Opal_Device this, Opal_ShaderBindingTable shader_binding_table)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(shader_binding_table);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceDestroyCommandAllocator(Opal_Device this, Opal_CommandAllocator command_allocator)
{
	assert(this);
	assert(command_allocator);

	Opal_PoolHandle handle = (Opal_PoolHandle)command_allocator;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;

	opal_poolRemoveElement(&device_ptr->command_allocators, handle);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyCommandBuffer(Opal_Device this, Opal_CommandBuffer command_buffer)
{
	assert(this);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);

	WebGPU_CommandAllocator *command_allocator_ptr = (WebGPU_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, (Opal_PoolHandle)command_buffer_ptr->command_allocator);
	assert(command_allocator_ptr);

	assert(command_allocator_ptr->command_buffer_usage > 0);
	command_allocator_ptr->command_buffer_usage--;

	webgpu_destroyCommandBuffer(command_buffer_ptr);
	opal_poolRemoveElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyShader(Opal_Device this, Opal_Shader shader)
{
	assert(this);
	assert(shader);

	Opal_PoolHandle handle = (Opal_PoolHandle)shader;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_Shader *shader_ptr = (WebGPU_Shader *)opal_poolGetElement(&device_ptr->shaders, handle);
	assert(shader_ptr);

	opal_poolRemoveElement(&device_ptr->shaders, handle);

	webgpu_destroyShader(shader_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyDescriptorHeap(Opal_Device this, Opal_DescriptorHeap descriptor_heap)
{
	assert(this);
	assert(descriptor_heap);

	Opal_PoolHandle handle = (Opal_PoolHandle)descriptor_heap;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;

	opal_poolRemoveElement(&device_ptr->descriptor_heaps, handle);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyDescriptorSetLayout(Opal_Device this, Opal_DescriptorSetLayout descriptor_set_layout)
{
	assert(this);
	assert(descriptor_set_layout);

	Opal_PoolHandle handle = (Opal_PoolHandle)descriptor_set_layout;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_DescriptorSetLayout *layout_ptr = (WebGPU_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, handle);
	assert(layout_ptr);

	opal_poolRemoveElement(&device_ptr->descriptor_set_layouts, handle);

	webgpu_destroyDescriptorSetLayout(layout_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyPipelineLayout(Opal_Device this, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(pipeline_layout);

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline_layout;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_PipelineLayout *layout_ptr = (WebGPU_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, handle);
	assert(layout_ptr);

	opal_poolRemoveElement(&device_ptr->pipeline_layouts, handle);

	webgpu_destroyPipelineLayout(layout_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyGraphicsPipeline(Opal_Device this, Opal_GraphicsPipeline pipeline)
{
	assert(this);
	assert(pipeline);

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_GraphicsPipeline *pipeline_ptr = (WebGPU_GraphicsPipeline *)opal_poolGetElement(&device_ptr->graphics_pipelines, handle);
	assert(pipeline_ptr);

	opal_poolRemoveElement(&device_ptr->graphics_pipelines, handle);

	webgpu_destroyGraphicsPipeline(pipeline_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyComputePipeline(Opal_Device this, Opal_ComputePipeline pipeline)
{
	assert(this);
	assert(pipeline);

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_ComputePipeline *pipeline_ptr = (WebGPU_ComputePipeline *)opal_poolGetElement(&device_ptr->compute_pipelines, handle);
	assert(pipeline_ptr);

	opal_poolRemoveElement(&device_ptr->compute_pipelines, handle);

	webgpu_destroyComputePipeline(pipeline_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroyRaytracePipeline(Opal_Device this, Opal_RaytracePipeline pipeline)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(pipeline);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceDestroySwapchain(Opal_Device this, Opal_Swapchain swapchain)
{
	assert(this);
	assert(swapchain);

	Opal_PoolHandle handle = (Opal_PoolHandle)swapchain;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_Swapchain *swapchain_ptr = (WebGPU_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, handle);
	assert(swapchain_ptr);

	opal_poolRemoveElement(&device_ptr->swapchains, handle);

	webgpu_destroySwapchain(device_ptr, swapchain_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceDestroy(Opal_Device this)
{
	assert(this);

	WebGPU_Device *ptr = (WebGPU_Device *)this;

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->swapchains);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_Swapchain *swapchain_ptr = (WebGPU_Swapchain *)opal_poolGetElementByIndex(&ptr->swapchains, head);
			webgpu_destroySwapchain(ptr, swapchain_ptr);

			head = opal_poolGetNextIndex(&ptr->swapchains, head);
		}

		opal_poolShutdown(&ptr->swapchains);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->compute_pipelines);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_ComputePipeline *pipeline_ptr = (WebGPU_ComputePipeline *)opal_poolGetElementByIndex(&ptr->compute_pipelines, head);
			webgpu_destroyComputePipeline(pipeline_ptr);

			head = opal_poolGetNextIndex(&ptr->compute_pipelines, head);
		}

		opal_poolShutdown(&ptr->compute_pipelines);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->graphics_pipelines);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_GraphicsPipeline *pipeline_ptr = (WebGPU_GraphicsPipeline *)opal_poolGetElementByIndex(&ptr->graphics_pipelines, head);
			webgpu_destroyGraphicsPipeline(pipeline_ptr);

			head = opal_poolGetNextIndex(&ptr->graphics_pipelines, head);
		}

		opal_poolShutdown(&ptr->graphics_pipelines);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->pipeline_layouts);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_PipelineLayout *layout_ptr = (WebGPU_PipelineLayout *)opal_poolGetElementByIndex(&ptr->pipeline_layouts, head);
			webgpu_destroyPipelineLayout(layout_ptr);

			head = opal_poolGetNextIndex(&ptr->pipeline_layouts, head);
		}

		opal_poolShutdown(&ptr->pipeline_layouts);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->descriptor_sets);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_DescriptorSet *descriptor_set_ptr = (WebGPU_DescriptorSet *)opal_poolGetElementByIndex(&ptr->descriptor_sets, head);
			webgpu_destroyDescriptorSet(descriptor_set_ptr);

			head = opal_poolGetNextIndex(&ptr->descriptor_sets, head);
		}

		opal_poolShutdown(&ptr->descriptor_sets);
	}

	opal_poolShutdown(&ptr->descriptor_heaps);

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->descriptor_set_layouts);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_DescriptorSetLayout *layout_ptr = (WebGPU_DescriptorSetLayout *)opal_poolGetElementByIndex(&ptr->descriptor_set_layouts, head);
			webgpu_destroyDescriptorSetLayout(layout_ptr);

			head = opal_poolGetNextIndex(&ptr->descriptor_set_layouts, head);
		}

		opal_poolShutdown(&ptr->descriptor_set_layouts);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->shaders);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_Shader *shader_ptr = (WebGPU_Shader *)opal_poolGetElementByIndex(&ptr->shaders, head);
			webgpu_destroyShader(shader_ptr);

			head = opal_poolGetNextIndex(&ptr->shaders, head);
		}

		opal_poolShutdown(&ptr->shaders);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->command_buffers);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_CommandBuffer *buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElementByIndex(&ptr->command_buffers, head);
			webgpu_destroyCommandBuffer(buffer_ptr);

			head = opal_poolGetNextIndex(&ptr->command_buffers, head);
		}

		opal_poolShutdown(&ptr->command_buffers);
	}

	opal_poolShutdown(&ptr->command_allocators);

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->samplers);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_Sampler *sampler_ptr = (WebGPU_Sampler *)opal_poolGetElementByIndex(&ptr->samplers, head);
			webgpu_destroySampler(sampler_ptr);

			head = opal_poolGetNextIndex(&ptr->samplers, head);
		}

		opal_poolShutdown(&ptr->samplers);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->texture_views);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_TextureView *texture_view_ptr = (WebGPU_TextureView *)opal_poolGetElementByIndex(&ptr->texture_views, head);
			webgpu_destroyTextureView(texture_view_ptr);

			head = opal_poolGetNextIndex(&ptr->texture_views, head);
		}

		opal_poolShutdown(&ptr->texture_views);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->textures);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_Texture *texture_ptr = (WebGPU_Texture *)opal_poolGetElementByIndex(&ptr->textures, head);
			webgpu_destroyTexture(texture_ptr);

			head = opal_poolGetNextIndex(&ptr->textures, head);
		}

		opal_poolShutdown(&ptr->textures);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->buffers);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_Buffer *buffer_ptr = (WebGPU_Buffer *)opal_poolGetElementByIndex(&ptr->buffers, head);
			webgpu_destroyBuffer(buffer_ptr);

			head = opal_poolGetNextIndex(&ptr->buffers, head);
		}

		opal_poolShutdown(&ptr->buffers);
	}

	opal_poolShutdown(&ptr->fences);
	opal_poolShutdown(&ptr->semaphores);

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->queues);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			WebGPU_Queue *queue_ptr = (WebGPU_Queue *)opal_poolGetElementByIndex(&ptr->queues, head);
			webgpu_destroyQueue(queue_ptr);

			head = opal_poolGetNextIndex(&ptr->queues, head);
		}

		opal_poolShutdown(&ptr->queues);
	}

	opal_bumpShutdown(&ptr->bump);

	wgpuDeviceDestroy(ptr->device);
	wgpuDeviceRelease(ptr->device);
	wgpuAdapterRelease(ptr->adapter);

	free(ptr);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceBuildShaderBindingTable(Opal_Device this, Opal_ShaderBindingTable shader_binding_table, const Opal_ShaderBindingTableBuildDesc *desc)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(shader_binding_table);
	OPAL_UNUSED(desc);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceBuildAccelerationStructureInstanceBuffer(Opal_Device this, const Opal_AccelerationStructureInstanceBufferBuildDesc *desc)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(desc);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceResetCommandAllocator(Opal_Device this, Opal_CommandAllocator command_allocator)
{
	assert(this);
	assert(command_allocator);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandAllocator *command_allocator_ptr = (WebGPU_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, (Opal_PoolHandle)command_allocator);
	assert(command_allocator_ptr);

	command_allocator_ptr->command_buffer_usage = 0;

	// TODO: fix memory leak caused by orphaned WebGPU_CommandBuffer instances

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceAllocateDescriptorSet(Opal_Device this, const Opal_DescriptorSetAllocationDesc *desc, Opal_DescriptorSet *descriptor_set)
{
	assert(this);
	assert(desc);
	assert(descriptor_set);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	// NOTE: WebGPU doesn't allow creating empty bindgroups
	if (desc->num_entries == 0)
		return OPAL_NOT_SUPPORTED;

	assert(desc->entries);

	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_DescriptorSetLayout *descriptor_set_layout_ptr = (WebGPU_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)desc->layout);
	assert(descriptor_set_layout_ptr);

	uint32_t dynamic = (descriptor_set_layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0;

	WebGPU_DescriptorHeap *descriptor_heap_ptr = NULL;

	if (!dynamic)
	{
		descriptor_heap_ptr = (WebGPU_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)desc->heap);
		assert(descriptor_heap_ptr);

		uint32_t resource_requirement = descriptor_heap_ptr->resource_usage + descriptor_set_layout_ptr->num_resource_descriptors;
		if (resource_requirement > descriptor_heap_ptr->resource_limit)
			return OPAL_NO_MEMORY;

		uint32_t sampler_requirement = descriptor_heap_ptr->sampler_usage + descriptor_set_layout_ptr->num_sampler_descriptors;
		if (sampler_requirement > descriptor_heap_ptr->sampler_limit)
			return OPAL_NO_MEMORY;
	}

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(WGPUBindGroupEntry) * desc->num_entries);

	WGPUBindGroupEntry *webgpu_entries = (WGPUBindGroupEntry *)device_ptr->bump.data;
	memset(webgpu_entries, 0, sizeof(WGPUBindGroupEntry) * desc->num_entries);

	for (uint32_t i = 0; i < desc->num_entries; ++i)
	{
		uint32_t binding = desc->entries[i].binding;
		Opal_DescriptorType type = OPAL_DESCRIPTOR_TYPE_ENUM_MAX;

		// TODO: replace naive O(N) layout <-> binding search loop by O(1) hashmap lookup
		for (uint32_t j = 0; j < descriptor_set_layout_ptr->num_bindings; ++j)
		{
			if (descriptor_set_layout_ptr->bindings[j].binding == binding)
			{
				type = descriptor_set_layout_ptr->bindings[j].type;
				break;
			}
		}

		if (type == OPAL_DESCRIPTOR_TYPE_ENUM_MAX)
			return OPAL_INVALID_BINDING_INDEX;

		webgpu_entries[i].binding = binding;

		switch (type)
		{
			case OPAL_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
			{
				Opal_BufferView data = desc->entries[i].data.buffer_view;

				WebGPU_Buffer *buffer_ptr = (WebGPU_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)data.buffer);
				assert(buffer_ptr);

				webgpu_entries[i].buffer = buffer_ptr->buffer;
				webgpu_entries[i].size = data.size;
				webgpu_entries[i].offset = data.offset;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER_READONLY:
			{
				Opal_StorageBufferView data = desc->entries[i].data.storage_buffer_view;

				WebGPU_Buffer *buffer_ptr = (WebGPU_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)data.buffer);
				assert(buffer_ptr);

				webgpu_entries[i].buffer = buffer_ptr->buffer;
				webgpu_entries[i].size = data.element_size * data.num_elements;
				webgpu_entries[i].offset = data.offset;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_1D:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_2D:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_2D_ARRAY:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_CUBE:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_CUBE_ARRAY:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_3D:
			case OPAL_DESCRIPTOR_TYPE_MULTISAMPLED_TEXTURE_2D:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_1D:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_2D:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_2D_ARRAY:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_3D:
			{
				Opal_TextureView data = desc->entries[i].data.texture_view;

				WebGPU_TextureView *texture_view_ptr = (WebGPU_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)data);
				assert(texture_view_ptr);
				assert(texture_view_ptr->plane_count == 1);

				webgpu_entries[i].textureView = texture_view_ptr->texture_view;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_SAMPLER:
			case OPAL_DESCRIPTOR_TYPE_COMPARE_SAMPLER:
			{
				Opal_Sampler data = desc->entries[i].data.sampler;

				WebGPU_Sampler *sampler_ptr = (WebGPU_Sampler *)opal_poolGetElement(&device_ptr->samplers, (Opal_PoolHandle)data);
				assert(sampler_ptr);

				webgpu_entries[i].sampler = sampler_ptr->sampler;
			}
			break;

			default:
				assert(0);
		}
	}

	WGPUBindGroupDescriptor group_info = {0};
	group_info.layout = descriptor_set_layout_ptr->layout;
	group_info.entryCount = desc->num_entries;
	group_info.entries = webgpu_entries;

	WGPUBindGroup webgpu_bind_group = wgpuDeviceCreateBindGroup(webgpu_device, &group_info);
	if (webgpu_bind_group == NULL)
		return OPAL_WEBGPU_ERROR;

	if (!dynamic)
	{
		descriptor_heap_ptr->resource_usage += descriptor_set_layout_ptr->num_resource_descriptors;
		assert(descriptor_heap_ptr->resource_usage <= descriptor_heap_ptr->resource_limit);

		descriptor_heap_ptr->sampler_usage += descriptor_set_layout_ptr->num_sampler_descriptors;
		assert(descriptor_heap_ptr->sampler_usage <= descriptor_heap_ptr->sampler_limit);
	}

	WebGPU_DescriptorSet result = {0};
	result.group = webgpu_bind_group;
	result.layout = desc->layout;
	result.heap = desc->heap;

	*descriptor_set = (Opal_DescriptorSet)opal_poolAddElement(&device_ptr->descriptor_sets, &result);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceFreeDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(descriptor_set);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_DescriptorSet *descriptor_set_ptr = (WebGPU_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	WebGPU_DescriptorSetLayout *descriptor_set_layout_ptr = (WebGPU_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)descriptor_set_ptr->layout);
	assert(descriptor_set_layout_ptr);

	uint32_t dynamic = (descriptor_set_layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0;

	if (!dynamic)
	{
		WebGPU_DescriptorHeap *descriptor_heap_ptr = (WebGPU_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)descriptor_set_ptr->heap);
		assert(descriptor_heap_ptr);

		assert(descriptor_heap_ptr->resource_usage >= descriptor_set_layout_ptr->num_resource_descriptors);
		descriptor_heap_ptr->resource_usage -= descriptor_set_layout_ptr->num_resource_descriptors;

		assert(descriptor_heap_ptr->sampler_usage >= descriptor_set_layout_ptr->num_sampler_descriptors);
		descriptor_heap_ptr->sampler_usage -= descriptor_set_layout_ptr->num_sampler_descriptors;
	}

	webgpu_destroyDescriptorSet(descriptor_set_ptr);
	opal_poolRemoveElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceMapBuffer(Opal_Device this, Opal_Buffer buffer, void **ptr)
{
	assert(this);
	assert(buffer);
	assert(ptr);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WebGPU_Buffer *buffer_ptr = (WebGPU_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer);
	assert(buffer_ptr);

	if (buffer_ptr->map_flags == 0)
		return OPAL_BUFFER_NONMAPPABLE;

	if (buffer_ptr->map_count == 0)
	{
		wgpuBufferMapAsync(buffer_ptr->buffer, buffer_ptr->map_flags, 0, (size_t)buffer_ptr->size, webgpu_deviceOnBufferMapCallback, NULL);

		while (wgpuBufferGetMapState(buffer_ptr->buffer) == WGPUBufferMapState_Pending)
			emscripten_sleep(0);

		if (device_ptr->lost)
			return OPAL_DEVICE_LOST;

		if (wgpuBufferGetMapState(buffer_ptr->buffer) != WGPUBufferMapState_Mapped)
			return OPAL_WEBGPU_ERROR;

		if (buffer_ptr->map_flags & WGPUMapMode_Read)
			buffer_ptr->mapped_ptr = (void *)wgpuBufferGetConstMappedRange(buffer_ptr->buffer, 0, (size_t)buffer_ptr->size);
		else
			buffer_ptr->mapped_ptr = wgpuBufferGetMappedRange(buffer_ptr->buffer, 0, (size_t)buffer_ptr->size);

		if (buffer_ptr->mapped_ptr == NULL)
			return OPAL_WEBGPU_ERROR;
	}

	assert(buffer_ptr->mapped_ptr);

	buffer_ptr->map_count++;
	*ptr = buffer_ptr->mapped_ptr;

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceUnmapBuffer(Opal_Device this, Opal_Buffer buffer)
{
	assert(this);
	assert(buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_Buffer *buffer_ptr = (WebGPU_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer);
	assert(buffer_ptr);

	if (buffer_ptr->map_flags == 0)
		return OPAL_BUFFER_NONMAPPABLE;

	assert(buffer_ptr->map_count > 0);
	buffer_ptr->map_count--;

	if (buffer_ptr->map_count == 0)
	{
		wgpuBufferUnmap(buffer_ptr->buffer);
		buffer_ptr->mapped_ptr = NULL;
	}
	
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceWriteBuffer(Opal_Device this, Opal_Buffer buffer, uint64_t offset, const void *data, uint64_t size)
{
	assert(this);
	assert(buffer);
	assert(data);
	assert(size > 0);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WebGPU_Queue *queue_ptr = (WebGPU_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)device_ptr->queue);
	assert(queue_ptr);

	WebGPU_Buffer *buffer_ptr = (WebGPU_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer);
	assert(buffer_ptr);

	wgpuQueueWriteBuffer(queue_ptr->queue, buffer_ptr->buffer, offset, data, (size_t)size);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceUpdateDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set, uint32_t num_entries, const Opal_DescriptorSetEntry *entries)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(descriptor_set);
	OPAL_UNUSED(num_entries);
	OPAL_UNUSED(entries);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceBeginCommandBuffer(Opal_Device this, Opal_CommandBuffer command_buffer)
{
	assert(this);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_encoder == NULL);
	
	WGPUCommandEncoder webgpu_encoder = wgpuDeviceCreateCommandEncoder(webgpu_device, NULL);
	if (webgpu_encoder == NULL)
		return OPAL_WEBGPU_ERROR;

	command_buffer_ptr->command_encoder = webgpu_encoder;
	command_buffer_ptr->pipeline_layout = OPAL_NULL_HANDLE;

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceEndCommandBuffer(Opal_Device this, Opal_CommandBuffer command_buffer)
{
	assert(this);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_encoder);
	
	WGPUCommandBuffer webgpu_command_buffer = wgpuCommandEncoderFinish(command_buffer_ptr->command_encoder, NULL);
	if (webgpu_command_buffer == NULL)
		return OPAL_WEBGPU_ERROR;

	wgpuCommandEncoderRelease(command_buffer_ptr->command_encoder);

	command_buffer_ptr->command_encoder = NULL;
	command_buffer_ptr->command_buffer = webgpu_command_buffer;

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceQuerySemaphore(Opal_Device this, Opal_Semaphore semaphore, uint64_t *value)
{
	assert(this);
	assert(semaphore);
	assert(value);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WebGPU_Semaphore *semaphore_ptr = (WebGPU_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)semaphore);
	assert(semaphore_ptr);

	*value = semaphore_ptr->value;
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceSignalSemaphore(Opal_Device this, Opal_Semaphore semaphore, uint64_t value)
{
	assert(this);
	assert(semaphore);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WebGPU_Semaphore *semaphore_ptr = (WebGPU_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)semaphore);
	assert(semaphore_ptr);
	assert(semaphore_ptr->value <= value);

	semaphore_ptr->value = value;
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceWaitSemaphore(Opal_Device this, Opal_Semaphore semaphore, uint64_t value, uint64_t timeout_milliseconds)
{
	assert(this);
	assert(semaphore);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;

	WebGPU_Semaphore *semaphore_ptr = (WebGPU_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)semaphore);
	assert(semaphore_ptr);

	uint64_t current_timeout = timeout_milliseconds;
	while (!device_ptr->lost)
	{
		if (semaphore_ptr->value >= value)
			return OPAL_SUCCESS;

		if (current_timeout-- == 0)
			return OPAL_WAIT_TIMEOUT;

		emscripten_sleep(0);
	}

	return OPAL_DEVICE_LOST;
}

static Opal_Result webgpu_deviceWaitQueue(Opal_Device this, Opal_Queue queue)
{
	assert(this);
	assert(queue);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WebGPU_Queue *queue_ptr = (WebGPU_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)queue);
	assert(queue_ptr);

	while (opal_ringGetSize(&queue_ptr->submit_ring) != 0)
		emscripten_sleep(0);

	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceWaitIdle(Opal_Device this)
{
	assert(this);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	return webgpu_deviceWaitQueue(this, device_ptr->queue);
}

static Opal_Result webgpu_deviceSubmit(Opal_Device this, Opal_Queue queue, const Opal_SubmitDesc *desc)
{
	assert(this);
	assert(queue);
	assert(desc);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	assert(queue == device_ptr->queue);

	WebGPU_Queue *queue_ptr = (WebGPU_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)queue);
	assert(queue_ptr);

	WGPUQueue webgpu_queue = queue_ptr->queue;

	// ignore wait semaphores?

	opal_ringWrite(&queue_ptr->submit_ring, &desc->num_signal_semaphores, sizeof(uint32_t));
	opal_ringWrite(&queue_ptr->submit_ring, &desc->num_signal_swapchains, sizeof(uint32_t));
	opal_ringWrite(&queue_ptr->submit_ring, desc->signal_semaphores, sizeof(Opal_Semaphore) * desc->num_signal_semaphores);
	opal_ringWrite(&queue_ptr->submit_ring, desc->signal_values, sizeof(uint64_t) * desc->num_signal_semaphores);
	opal_ringWrite(&queue_ptr->submit_ring, desc->signal_swapchains, sizeof(Opal_Swapchain) * desc->num_signal_swapchains);

	for (uint32_t i = 0; i < desc->num_signal_swapchains; ++i)
	{
		WebGPU_Swapchain *swapchain_ptr = (WebGPU_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)desc->signal_swapchains[i]);
		assert(swapchain_ptr);

		opal_ringWrite(&queue_ptr->submit_ring, &swapchain_ptr->wait_value, sizeof(uint64_t));
	}

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(WGPUCommandBuffer) * desc->num_command_buffers);

	WGPUCommandBuffer *command_buffers = (WGPUCommandBuffer *)device_ptr->bump.data;
	for (uint32_t i = 0; i < desc->num_command_buffers; ++i)
	{
		WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)desc->command_buffers[i]);
		assert(command_buffer_ptr);
		assert(command_buffer_ptr->command_buffer);

		command_buffers[i] = command_buffer_ptr->command_buffer;
	}

	wgpuQueueSubmit(webgpu_queue, desc->num_command_buffers, command_buffers);
	wgpuQueueOnSubmittedWorkDone(webgpu_queue, webgpu_deviceOnSubmittedWorkDoneCallback, queue_ptr->submit_info);

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceAcquire(Opal_Device this, Opal_Swapchain swapchain, Opal_Texture *texture, Opal_TextureView *texture_view)
{
	assert(this);
	assert(swapchain);
	assert(texture);
	assert(texture_view);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_Swapchain *swapchain_ptr = (WebGPU_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)swapchain);
	assert(swapchain_ptr);

	webgpu_releaseSwapchainTexture(device_ptr, swapchain_ptr);

	WGPUTexture webgpu_texture = wgpuSwapChainGetCurrentTexture(swapchain_ptr->swapchain);
	if (webgpu_texture == NULL)
		return OPAL_WEBGPU_ERROR;

	WGPUTextureView webgpu_texture_view = wgpuTextureCreateView(webgpu_texture, NULL);
	if (webgpu_texture_view == NULL)
	{
		wgpuTextureRelease(webgpu_texture);
		return OPAL_WEBGPU_ERROR;
	}

	WebGPU_Texture texture_result = {0};
	texture_result.texture = webgpu_texture;
	texture_result.format = swapchain_ptr->format;
	texture_result.dimension = WGPUTextureDimension_2D;
	texture_result.layer_count = 1;
	texture_result.swapchain_texture = 1;

	WebGPU_TextureView result = {0};
	result.texture_view = webgpu_texture_view;
	result.aspect = WGPUTextureAspect_All;
	result.layer_count = 1;
	result.plane_count = 1;
	result.format = swapchain_ptr->format;
	result.swapchain_texture = 1;

	swapchain_ptr->current_texture = (Opal_Texture)opal_poolAddElement(&device_ptr->textures, &texture_result);
	swapchain_ptr->current_texture_view = (Opal_TextureView)opal_poolAddElement(&device_ptr->texture_views, &result);
	swapchain_ptr->wait_value = swapchain_ptr->semaphore_value + 1;

	*texture = swapchain_ptr->current_texture;
	*texture_view = swapchain_ptr->current_texture_view;
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_devicePresent(Opal_Device this, Opal_Swapchain swapchain)
{
	OPAL_UNUSED(swapchain);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdSetDescriptorHeap(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorHeap heap)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(heap);

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdBeginGraphicsPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_FramebufferDesc *framebuffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);
	assert(framebuffer);

	OPAL_UNUSED(barriers);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_NONE);
	assert(command_buffer_ptr->command_encoder);

	WGPUCommandEncoder webgpu_encoder = command_buffer_ptr->command_encoder;

	WGPURenderPassColorAttachment *webgpu_colors = NULL;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(WGPURenderPassColorAttachment) * framebuffer->num_color_attachments);

	if (framebuffer->num_color_attachments > 0)
		webgpu_colors = (WGPURenderPassColorAttachment *)device_ptr->bump.data;

	for (uint32_t i = 0; i < framebuffer->num_color_attachments; ++i)
	{
		const Opal_FramebufferAttachment *opal_attachment = &framebuffer->color_attachments[i];

		WebGPU_TextureView *texture_view_ptr = (WebGPU_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)opal_attachment->texture_view);
		assert(texture_view_ptr);
		assert(texture_view_ptr->layer_count == 1);

		WGPURenderPassColorAttachment *webgpu_color = &webgpu_colors[i];

		WebGPU_TextureView *resolve_texture_view_ptr = (WebGPU_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)opal_attachment->resolve_texture_view);
		assert(resolve_texture_view_ptr == NULL || resolve_texture_view_ptr->layer_count == 1);

		webgpu_color->view = texture_view_ptr->texture_view;
		webgpu_color->resolveTarget = (resolve_texture_view_ptr) ? resolve_texture_view_ptr->texture_view : NULL;
		webgpu_color->depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
		webgpu_color->loadOp = webgpu_helperToLoadOp(opal_attachment->load_op);
		webgpu_color->storeOp = webgpu_helperToStoreOp(opal_attachment->store_op);
		webgpu_color->clearValue.r = opal_attachment->clear_value.color.f[0];
		webgpu_color->clearValue.g = opal_attachment->clear_value.color.f[1];
		webgpu_color->clearValue.b = opal_attachment->clear_value.color.f[2];
		webgpu_color->clearValue.a = opal_attachment->clear_value.color.f[3];
	}

	WGPURenderPassDepthStencilAttachment webgpu_depthstencil = {0};

	if (framebuffer->depth_stencil_attachment)
	{
		const Opal_FramebufferAttachment *opal_attachment = framebuffer->depth_stencil_attachment;
		assert(opal_attachment->resolve_texture_view == OPAL_NULL_HANDLE);

		WebGPU_TextureView *texture_view_ptr = (WebGPU_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)opal_attachment->texture_view);
		assert(texture_view_ptr);
		assert(texture_view_ptr->layer_count == 1);
		assert(texture_view_ptr->plane_count == opal_formatGetPlaneCount(texture_view_ptr->format));

		webgpu_depthstencil.view = texture_view_ptr->texture_view;
		webgpu_depthstencil.depthLoadOp = webgpu_helperToLoadOp(opal_attachment->load_op);
		webgpu_depthstencil.depthStoreOp = webgpu_helperToStoreOp(opal_attachment->store_op);
		webgpu_depthstencil.depthClearValue = opal_attachment->clear_value.depth_stencil.depth;

		if (texture_view_ptr->aspect != WGPUTextureAspect_DepthOnly)
		{
			webgpu_depthstencil.stencilLoadOp = webgpu_helperToLoadOp(opal_attachment->load_op);
			webgpu_depthstencil.stencilStoreOp = webgpu_helperToStoreOp(opal_attachment->store_op);
			webgpu_depthstencil.stencilClearValue = opal_attachment->clear_value.depth_stencil.stencil;
		}
	}

	WGPURenderPassDescriptor pass_info = {0};
	pass_info.colorAttachmentCount = framebuffer->num_color_attachments;
	pass_info.colorAttachments = webgpu_colors;

	if (framebuffer->depth_stencil_attachment)
		pass_info.depthStencilAttachment = &webgpu_depthstencil;

	WGPURenderPassEncoder pass_encoder = wgpuCommandEncoderBeginRenderPass(webgpu_encoder, &pass_info);
	if (pass_encoder == NULL)
		return OPAL_WEBGPU_ERROR;

	command_buffer_ptr->render_pass_encoder = pass_encoder;
	command_buffer_ptr->pass = WEBGPU_PASS_TYPE_GRAPHICS;
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdGraphicsSetPipelineLayout(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_GRAPHICS);

	command_buffer_ptr->pipeline_layout = pipeline_layout;
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdGraphicsSetPipeline(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_GraphicsPipeline pipeline)
{
	assert(this);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->render_pass_encoder);

	WebGPU_GraphicsPipeline *pipeline_ptr = (WebGPU_GraphicsPipeline *)opal_poolGetElement(&device_ptr->graphics_pipelines, (Opal_PoolHandle)pipeline);
	assert(pipeline_ptr);
	assert(pipeline_ptr->pipeline);

	WGPURenderPassEncoder webgpu_render_encoder = command_buffer_ptr->render_pass_encoder;
	wgpuRenderPassEncoderSetPipeline(webgpu_render_encoder, pipeline_ptr->pipeline);

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdGraphicsSetDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(command_buffer);
	assert(descriptor_set);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->render_pass_encoder);

	WebGPU_DescriptorSet *descriptor_set_ptr = (WebGPU_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	WGPURenderPassEncoder webgpu_render_encoder = command_buffer_ptr->render_pass_encoder;
	wgpuRenderPassEncoderSetBindGroup(webgpu_render_encoder, index, descriptor_set_ptr->group, 0, NULL);

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdGraphicsSetDynamicDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	assert(this);
	assert(command_buffer);
	assert(descriptor_set);
	assert(num_dynamic_offsets == 0 || dynamic_offsets);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->render_pass_encoder);

	WebGPU_PipelineLayout *pipeline_layout_ptr = (WebGPU_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)command_buffer_ptr->pipeline_layout);
	assert(pipeline_layout_ptr);
	assert(pipeline_layout_ptr->dynamic_set_index != UINT32_MAX);

	WebGPU_DescriptorSet *descriptor_set_ptr = (WebGPU_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	wgpuRenderPassEncoderSetBindGroup(command_buffer_ptr->render_pass_encoder, pipeline_layout_ptr->dynamic_set_index, descriptor_set_ptr->group, num_dynamic_offsets, dynamic_offsets);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdGraphicsSetVertexBuffers(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t first_index, uint32_t num_vertex_buffers, const Opal_VertexBufferView *vertex_buffers)
{
	assert(this);
	assert(command_buffer);
	assert(num_vertex_buffers > 0);
	assert(vertex_buffers);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->render_pass_encoder);

	WGPURenderPassEncoder webgpu_render_encoder = command_buffer_ptr->render_pass_encoder;
	for (uint32_t i = 0; i < num_vertex_buffers; ++i)
	{
		Opal_VertexBufferView view = vertex_buffers[i];

		WebGPU_Buffer *buffer_ptr = (WebGPU_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)view.buffer);
		assert(buffer_ptr);

		wgpuRenderPassEncoderSetVertexBuffer(webgpu_render_encoder, first_index + i, buffer_ptr->buffer, view.offset, view.size);
	}

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdGraphicsSetIndexBuffer(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_IndexBufferView index_buffer)
{
	assert(this);
	assert(command_buffer);
	assert(index_buffer.buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->render_pass_encoder);

	WGPURenderPassEncoder webgpu_render_encoder = command_buffer_ptr->render_pass_encoder;

	WebGPU_Buffer *buffer_ptr = (WebGPU_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)index_buffer.buffer);
	assert(buffer_ptr);

	WGPUIndexFormat webgpu_index_format = webgpu_helperToIndexFormat(index_buffer.format);

	wgpuRenderPassEncoderSetIndexBuffer(webgpu_render_encoder, buffer_ptr->buffer, webgpu_index_format, index_buffer.offset, index_buffer.size);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdGraphicsSetViewport(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_Viewport viewport)
{
	assert(this);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->render_pass_encoder);

	WGPURenderPassEncoder webgpu_render_encoder = command_buffer_ptr->render_pass_encoder;

	wgpuRenderPassEncoderSetViewport(webgpu_render_encoder, viewport.x, viewport.y, viewport.width, viewport.height, viewport.min_depth, viewport.max_depth);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdGraphicsSetScissor(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
	assert(this);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->render_pass_encoder);

	WGPURenderPassEncoder webgpu_render_encoder = command_buffer_ptr->render_pass_encoder;

	wgpuRenderPassEncoderSetScissorRect(webgpu_render_encoder, x, y, width, height);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdGraphicsDraw(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_vertices, uint32_t num_instances, uint32_t base_vertex, uint32_t base_instance)
{
	assert(this);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->render_pass_encoder);

	WGPURenderPassEncoder webgpu_render_encoder = command_buffer_ptr->render_pass_encoder;

	wgpuRenderPassEncoderDraw(webgpu_render_encoder, num_vertices, num_instances, base_vertex, base_instance);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdGraphicsDrawIndexed(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_indices, uint32_t num_instances, uint32_t base_index, int32_t vertex_offset, uint32_t base_instance)
{
	assert(this);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->render_pass_encoder);

	WGPURenderPassEncoder webgpu_render_encoder = command_buffer_ptr->render_pass_encoder;

	wgpuRenderPassEncoderDrawIndexed(webgpu_render_encoder, num_indices, num_instances, base_index, vertex_offset, base_instance);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdGraphicsMeshletDispatch(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_threadgroups_x, uint32_t num_threadgroups_y, uint32_t num_threadgroups_z)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(num_threadgroups_x);
	OPAL_UNUSED(num_threadgroups_y);
	OPAL_UNUSED(num_threadgroups_z);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCmdEndGraphicsPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	OPAL_UNUSED(barriers);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->render_pass_encoder);

	WGPURenderPassEncoder webgpu_encoder = command_buffer_ptr->render_pass_encoder;

	wgpuRenderPassEncoderEnd(webgpu_encoder);
	wgpuRenderPassEncoderRelease(webgpu_encoder);

	command_buffer_ptr->render_pass_encoder = NULL;
	command_buffer_ptr->pass = WEBGPU_PASS_TYPE_NONE;
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdBeginComputePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	OPAL_UNUSED(barriers);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_NONE);
	assert(command_buffer_ptr->command_encoder);

	WGPUCommandEncoder webgpu_encoder = command_buffer_ptr->command_encoder;

	WGPUComputePassEncoder pass_encoder = wgpuCommandEncoderBeginComputePass(webgpu_encoder, NULL);
	if (pass_encoder == NULL)
		return OPAL_WEBGPU_ERROR;

	command_buffer_ptr->compute_pass_encoder = pass_encoder;
	command_buffer_ptr->pass = WEBGPU_PASS_TYPE_COMPUTE;
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdComputeSetPipelineLayout(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_COMPUTE);

	command_buffer_ptr->pipeline_layout = pipeline_layout;
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdComputeSetPipeline(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_ComputePipeline pipeline)
{
	assert(this);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_COMPUTE);
	assert(command_buffer_ptr->compute_pass_encoder);

	WebGPU_ComputePipeline *pipeline_ptr = (WebGPU_ComputePipeline *)opal_poolGetElement(&device_ptr->compute_pipelines, (Opal_PoolHandle)pipeline);
	assert(pipeline_ptr);
	assert(pipeline_ptr->pipeline);

	WGPUComputePassEncoder webgpu_compute_encoder = command_buffer_ptr->compute_pass_encoder;
	wgpuComputePassEncoderSetPipeline(webgpu_compute_encoder, pipeline_ptr->pipeline);

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdComputeSetDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(command_buffer);
	assert(descriptor_set);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_COMPUTE);
	assert(command_buffer_ptr->compute_pass_encoder);

	WebGPU_DescriptorSet *descriptor_set_ptr = (WebGPU_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	WGPUComputePassEncoder webgpu_compute_encoder = command_buffer_ptr->compute_pass_encoder;
	wgpuComputePassEncoderSetBindGroup(webgpu_compute_encoder, index, descriptor_set_ptr->group, 0, NULL);

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdComputeSetDynamicDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	assert(this);
	assert(command_buffer);
	assert(descriptor_set);
	assert(num_dynamic_offsets == 0 || dynamic_offsets);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_COMPUTE);
	assert(command_buffer_ptr->compute_pass_encoder);

	WebGPU_PipelineLayout *pipeline_layout_ptr = (WebGPU_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)command_buffer_ptr->pipeline_layout);
	assert(pipeline_layout_ptr);
	assert(pipeline_layout_ptr->dynamic_set_index != UINT32_MAX);

	WebGPU_DescriptorSet *descriptor_set_ptr = (WebGPU_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	wgpuComputePassEncoderSetBindGroup(command_buffer_ptr->compute_pass_encoder, pipeline_layout_ptr->dynamic_set_index, descriptor_set_ptr->group, num_dynamic_offsets, dynamic_offsets);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdComputeMemoryBarrier(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_MemoryBarrierDesc *barriers)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(barriers);

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdComputeDispatch(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_threadgroups_x, uint32_t num_threadgroups_y, uint32_t num_threadgroups_z)
{
	assert(this);
	assert(command_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_COMPUTE);
	assert(command_buffer_ptr->compute_pass_encoder);

	WGPUComputePassEncoder webgpu_compute_encoder = command_buffer_ptr->compute_pass_encoder;

	wgpuComputePassEncoderDispatchWorkgroups(webgpu_compute_encoder, num_threadgroups_x, num_threadgroups_y, num_threadgroups_z);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdEndComputePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	OPAL_UNUSED(barriers);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_COMPUTE);
	assert(command_buffer_ptr->compute_pass_encoder);

	WGPUComputePassEncoder webgpu_encoder = command_buffer_ptr->compute_pass_encoder;

	wgpuComputePassEncoderEnd(webgpu_encoder);
	wgpuComputePassEncoderRelease(webgpu_encoder);

	command_buffer_ptr->compute_pass_encoder = NULL;
	command_buffer_ptr->pass = WEBGPU_PASS_TYPE_NONE;
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdBeginRaytracePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(barriers);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCmdRaytraceSetPipelineLayout(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(pipeline_layout);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCmdRaytraceSetPipeline(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_RaytracePipeline pipeline)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(pipeline);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCmdRaytraceSetDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(index);
	OPAL_UNUSED(descriptor_set);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCmdRaytraceSetDynamicDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(descriptor_set);
	OPAL_UNUSED(num_dynamic_offsets);
	OPAL_UNUSED(dynamic_offsets);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCmdRaytraceSetShaderBindingTable(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_ShaderBindingTable shader_binding_table)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(shader_binding_table);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCmdRaytraceMemoryBarrier(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_MemoryBarrierDesc *barriers)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(barriers);

	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdRaytraceDispatch(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t width, uint32_t height, uint32_t depth)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(width);
	OPAL_UNUSED(height);
	OPAL_UNUSED(depth);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCmdEndRaytracePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(barriers);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCmdBeginCopyPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	OPAL_UNUSED(barriers);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_NONE);
	assert(command_buffer_ptr->render_pass_encoder == NULL);
	assert(command_buffer_ptr->compute_pass_encoder == NULL);

	command_buffer_ptr->pass = WEBGPU_PASS_TYPE_COPY;
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdCopyBufferToBuffer(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_Buffer src_buffer, uint64_t src_offset, Opal_Buffer dst_buffer, uint64_t dst_offset, uint64_t size)
{
	assert(this);
	assert(command_buffer);
	assert(src_buffer);
	assert(dst_buffer);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_COPY);
	assert(command_buffer_ptr->command_encoder);

	WGPUCommandEncoder webgpu_encoder = command_buffer_ptr->command_encoder;

	WebGPU_Buffer *src_buffer_ptr = (WebGPU_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)src_buffer);
	assert(src_buffer_ptr);

	WebGPU_Buffer *dst_buffer_ptr = (WebGPU_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)dst_buffer);
	assert(dst_buffer_ptr);

	wgpuCommandEncoderCopyBufferToBuffer(webgpu_encoder, src_buffer_ptr->buffer, src_offset, dst_buffer_ptr->buffer, dst_offset, size);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdCopyBufferToTexture(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_BufferTextureRegion src, Opal_TextureRegion dst, Opal_Extent3D size)
{
	assert(this);
	assert(command_buffer);
	assert(src.buffer);
	assert(src.slice_size >= (uint64_t)src.row_size * src.num_rows);
	assert(src.slice_size % src.row_size == 0);
	assert(dst.texture);
	assert(dst.layer_count > 0);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_COPY);
	assert(command_buffer_ptr->command_encoder);

	WGPUCommandEncoder webgpu_encoder = command_buffer_ptr->command_encoder;

	WebGPU_Buffer *src_buffer_ptr = (WebGPU_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)src.buffer);
	assert(src_buffer_ptr);

	WebGPU_Texture *dst_texture_ptr = (WebGPU_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)dst.texture);
	assert(dst_texture_ptr);

	uint32_t dst_volume = (dst_texture_ptr->dimension == WGPUTextureDimension_3D);

	assert(dst.base_layer + dst.layer_count <= dst_texture_ptr->layer_count);
	assert(dst_volume || (dst.offset.z == 0 && size.depth == 1));
	assert(dst_texture_ptr->format != OPAL_TEXTURE_FORMAT_D24_UNORM_S8_UINT || dst.plane != OPAL_TEXTURE_PLANE_DEPTH);

	WGPUImageCopyBuffer src_buffer_info = {0};
	src_buffer_info.layout.offset = src.offset;
	src_buffer_info.layout.bytesPerRow = src.row_size;
	src_buffer_info.layout.rowsPerImage = (uint32_t)(src.slice_size / src.row_size);
	src_buffer_info.buffer = src_buffer_ptr->buffer;

	WGPUImageCopyTexture dst_texture_info = {0};
	dst_texture_info.texture = dst_texture_ptr->texture;
	dst_texture_info.mipLevel = dst.mip;
	dst_texture_info.origin.x = dst.offset.x;
	dst_texture_info.origin.y = dst.offset.y;
	dst_texture_info.origin.z = dst_volume ? dst.offset.z : dst.base_layer;
	dst_texture_info.aspect = webgpu_helperToTexturePlaneAspect(dst_texture_ptr->format, dst.plane, 1);

	WGPUExtent3D copy_info = {0};
	copy_info.width = size.width;
	copy_info.height = size.height;
	copy_info.depthOrArrayLayers = dst_volume ? size.depth : dst.layer_count;

	wgpuCommandEncoderCopyBufferToTexture(webgpu_encoder, &src_buffer_info, &dst_texture_info, &copy_info);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdCopyTextureToBuffer(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_TextureRegion src, Opal_BufferTextureRegion dst, Opal_Extent3D size)
{
	assert(this);
	assert(command_buffer);
	assert(src.texture);
	assert(src.layer_count > 0);
	assert(dst.buffer);
	assert(dst.slice_size >= (uint64_t)dst.row_size * dst.num_rows);
	assert(dst.slice_size % dst.row_size == 0);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_COPY);
	assert(command_buffer_ptr->command_encoder);

	WGPUCommandEncoder webgpu_encoder = command_buffer_ptr->command_encoder;

	WebGPU_Texture *src_texture_ptr = (WebGPU_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)src.texture);
	assert(src_texture_ptr);

	uint32_t src_volume = (src_texture_ptr->dimension == WGPUTextureDimension_3D);

	assert(src.base_layer + src.layer_count <= src_texture_ptr->layer_count);
	assert(src_volume || (src.offset.z == 0 && size.depth == 1));
	assert(src_texture_ptr->format != OPAL_TEXTURE_FORMAT_D24_UNORM_S8_UINT || src.plane != OPAL_TEXTURE_PLANE_DEPTH);

	WebGPU_Buffer *dst_buffer_ptr = (WebGPU_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)dst.buffer);
	assert(dst_buffer_ptr);

	WGPUImageCopyTexture src_texture_info = {0};
	src_texture_info.texture = src_texture_ptr->texture;
	src_texture_info.mipLevel = src.mip;
	src_texture_info.origin.x = src.offset.x;
	src_texture_info.origin.y = src.offset.y;
	src_texture_info.origin.z = src_volume ? src.offset.z : src.base_layer;
	src_texture_info.aspect = webgpu_helperToTexturePlaneAspect(src_texture_ptr->format, src.plane, 1);

	WGPUImageCopyBuffer dst_buffer_info = {0};
	dst_buffer_info.layout.offset = dst.offset;
	dst_buffer_info.layout.bytesPerRow = dst.row_size;
	dst_buffer_info.layout.rowsPerImage = (uint32_t)(dst.slice_size / dst.row_size);
	dst_buffer_info.buffer = dst_buffer_ptr->buffer;

	WGPUExtent3D copy_info = {0};
	copy_info.width = size.width;
	copy_info.height = size.height;
	copy_info.depthOrArrayLayers = src_volume ? size.depth : src.layer_count;

	wgpuCommandEncoderCopyTextureToBuffer(webgpu_encoder, &src_texture_info, &dst_buffer_info, &copy_info);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdCopyTextureToTexture(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_TextureRegion src, Opal_TextureRegion dst, Opal_Extent3D size)
{
	assert(this);
	assert(command_buffer);
	assert(src.texture);
	assert(src.plane == 0);
	assert(src.layer_count > 0);
	assert(dst.texture);
	assert(dst.plane == 0);
	assert(dst.layer_count > 0);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;
	WGPUDevice webgpu_device = device_ptr->device;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_COPY);
	assert(command_buffer_ptr->command_encoder);

	WGPUCommandEncoder webgpu_encoder = command_buffer_ptr->command_encoder;

	WebGPU_Texture *src_texture_ptr = (WebGPU_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)src.texture);
	assert(src_texture_ptr);

	uint32_t src_volume = (src_texture_ptr->dimension == WGPUTextureDimension_3D);

	assert(src.base_layer + src.layer_count <= src_texture_ptr->layer_count);
	assert(src_volume || src.offset.z == 0);

	WebGPU_Texture *dst_texture_ptr = (WebGPU_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)dst.texture);
	assert(dst_texture_ptr);
	assert(opal_formatGetPlaneCount(src_texture_ptr->format) == opal_formatGetPlaneCount(dst_texture_ptr->format));

	uint32_t dst_volume = (dst_texture_ptr->dimension == WGPUTextureDimension_3D);

	assert(dst.base_layer + dst.layer_count <= dst_texture_ptr->layer_count);
	assert(dst_volume || dst.offset.z == 0);

	assert(src_volume || dst_volume || size.depth == 1);
	assert((src_volume ? size.depth : src.layer_count) == (dst_volume ? size.depth : dst.layer_count));

	WGPUImageCopyTexture src_texture_info = {0};
	src_texture_info.texture = src_texture_ptr->texture;
	src_texture_info.mipLevel = src.mip;
	src_texture_info.origin.x = src.offset.x;
	src_texture_info.origin.y = src.offset.y;
	src_texture_info.origin.z = src_volume ? src.offset.z : src.base_layer;
	src_texture_info.aspect = WGPUTextureAspect_All;

	WGPUImageCopyTexture dst_texture_info = {0};
	dst_texture_info.texture = dst_texture_ptr->texture;
	dst_texture_info.mipLevel = dst.mip;
	dst_texture_info.origin.x = dst.offset.x;
	dst_texture_info.origin.y = dst.offset.y;
	dst_texture_info.origin.z = dst_volume ? dst.offset.z : dst.base_layer;
	dst_texture_info.aspect = WGPUTextureAspect_All;

	WGPUExtent3D copy_info = {0};
	copy_info.width = size.width;
	copy_info.height = size.height;
	copy_info.depthOrArrayLayers = src_volume ? size.depth : src.layer_count;

	wgpuCommandEncoderCopyTextureToTexture(webgpu_encoder, &src_texture_info, &dst_texture_info, &copy_info);
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdEndCopyPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	OPAL_UNUSED(barriers);

	WebGPU_Device *device_ptr = (WebGPU_Device *)this;

	WebGPU_CommandBuffer *command_buffer_ptr = (WebGPU_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == WEBGPU_PASS_TYPE_COPY);
	assert(command_buffer_ptr->render_pass_encoder == NULL);
	assert(command_buffer_ptr->compute_pass_encoder == NULL);

	command_buffer_ptr->pass = WEBGPU_PASS_TYPE_NONE;
	return OPAL_SUCCESS;
}

static Opal_Result webgpu_deviceCmdBeginAccelerationStructurePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(barriers);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCmdAccelerationStructureBuild(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_AccelerationStructureBuildDesc *desc)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(desc);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCmdAccelerationStructureCopy(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_AccelerationStructureCopyDesc *desc)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(desc);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result webgpu_deviceCmdEndAccelerationStructurePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(barriers);

	return OPAL_NOT_SUPPORTED;
}

/*
 */
static Opal_DeviceTable device_vtbl =
{
	webgpu_deviceGetInfo,
	webgpu_deviceGetQueue,
	webgpu_deviceGetAccelerationStructurePrebuildInfo,
	webgpu_deviceGetBufferTextureLayout,
	webgpu_deviceGetSupportedSurfaceFormats,
	webgpu_deviceGetSupportedPresentModes,
	webgpu_deviceGetPreferredSurfaceFormat,
	webgpu_deviceGetPreferredSurfacePresentMode,

	webgpu_deviceCreateSemaphore,
	webgpu_deviceCreateFence,
	webgpu_deviceCreateBuffer,
	webgpu_deviceCreateTexture,
	webgpu_deviceCreateTextureView,
	webgpu_deviceCreateSampler,
	webgpu_deviceCreateAccelerationStructure,
	webgpu_deviceCreateShaderBindingTable,
	webgpu_deviceCreateCommandAllocator,
	webgpu_deviceCreateCommandBuffer,
	webgpu_deviceCreateShader,
	webgpu_deviceCreateDescriptorHeap,
	webgpu_deviceCreateDescriptorSetLayout,
	webgpu_deviceCreatePipelineLayout,
	webgpu_deviceCreateGraphicsPipeline,
	webgpu_deviceCreateMeshletPipeline,
	webgpu_deviceCreateComputePipeline,
	webgpu_deviceCreateRaytracePipeline,
	webgpu_deviceCreateSwapchain,

	webgpu_deviceDestroySemaphore,
	webgpu_deviceDestroyFence,
	webgpu_deviceDestroyBuffer,
	webgpu_deviceDestroyTexture,
	webgpu_deviceDestroyTextureView,
	webgpu_deviceDestroySampler,
	webgpu_deviceDestroyAccelerationStructure,
	webgpu_deviceDestroyShaderBindingTable,
	webgpu_deviceDestroyCommandAllocator,
	webgpu_deviceDestroyCommandBuffer,
	webgpu_deviceDestroyShader,
	webgpu_deviceDestroyDescriptorHeap,
	webgpu_deviceDestroyDescriptorSetLayout,
	webgpu_deviceDestroyPipelineLayout,
	webgpu_deviceDestroyGraphicsPipeline,
	webgpu_deviceDestroyComputePipeline,
	webgpu_deviceDestroyRaytracePipeline,
	webgpu_deviceDestroySwapchain,
	webgpu_deviceDestroy,

	webgpu_deviceBuildShaderBindingTable,
	webgpu_deviceBuildAccelerationStructureInstanceBuffer,
	webgpu_deviceResetCommandAllocator,
	webgpu_deviceAllocateDescriptorSet,
	webgpu_deviceFreeDescriptorSet,
	webgpu_deviceMapBuffer,
	webgpu_deviceUnmapBuffer,
	webgpu_deviceWriteBuffer,
	webgpu_deviceUpdateDescriptorSet,
	webgpu_deviceBeginCommandBuffer,
	webgpu_deviceEndCommandBuffer,
	webgpu_deviceQuerySemaphore,
	webgpu_deviceSignalSemaphore,
	webgpu_deviceWaitSemaphore,
	webgpu_deviceWaitQueue,
	webgpu_deviceWaitIdle,
	webgpu_deviceSubmit,
	webgpu_deviceAcquire,
	webgpu_devicePresent,

	webgpu_deviceCmdSetDescriptorHeap,

	webgpu_deviceCmdBeginGraphicsPass,
	webgpu_deviceCmdGraphicsSetPipelineLayout,
	webgpu_deviceCmdGraphicsSetPipeline,
	webgpu_deviceCmdGraphicsSetDescriptorSet,
	webgpu_deviceCmdGraphicsSetDynamicDescriptorSet,
	webgpu_deviceCmdGraphicsSetVertexBuffers,
	webgpu_deviceCmdGraphicsSetIndexBuffer,
	webgpu_deviceCmdGraphicsSetViewport,
	webgpu_deviceCmdGraphicsSetScissor,
	webgpu_deviceCmdGraphicsDraw,
	webgpu_deviceCmdGraphicsDrawIndexed,
	webgpu_deviceCmdGraphicsMeshletDispatch,
	webgpu_deviceCmdEndGraphicsPass,

	webgpu_deviceCmdBeginComputePass,
	webgpu_deviceCmdComputeSetPipelineLayout,
	webgpu_deviceCmdComputeSetPipeline,
	webgpu_deviceCmdComputeSetDescriptorSet,
	webgpu_deviceCmdComputeSetDynamicDescriptorSet,
	webgpu_deviceCmdComputeMemoryBarrier,
	webgpu_deviceCmdComputeDispatch,
	webgpu_deviceCmdEndComputePass,

	webgpu_deviceCmdBeginRaytracePass,
	webgpu_deviceCmdRaytraceSetPipelineLayout,
	webgpu_deviceCmdRaytraceSetPipeline,
	webgpu_deviceCmdRaytraceSetDescriptorSet,
	webgpu_deviceCmdRaytraceSetDynamicDescriptorSet,
	webgpu_deviceCmdRaytraceSetShaderBindingTable,
	webgpu_deviceCmdRaytraceMemoryBarrier,
	webgpu_deviceCmdRaytraceDispatch,
	webgpu_deviceCmdEndRaytracePass,

	webgpu_deviceCmdBeginCopyPass,
	webgpu_deviceCmdCopyBufferToBuffer,
	webgpu_deviceCmdCopyBufferToTexture,
	webgpu_deviceCmdCopyTextureToBuffer,
	webgpu_deviceCmdCopyTextureToTexture,
	webgpu_deviceCmdEndCopyPass,

	webgpu_deviceCmdBeginAccelerationStructurePass,
	webgpu_deviceCmdAccelerationStructureBuild,
	webgpu_deviceCmdAccelerationStructureCopy,
	webgpu_deviceCmdEndAccelerationStructurePass,
};

/*
 */
Opal_Result webgpu_opalGetDeviceTable(Opal_DeviceTable *device_table)
{
	assert(device_table);

	memcpy(device_table, &device_vtbl, sizeof(Opal_DeviceTable));
	return OPAL_SUCCESS;
}

Opal_Result webgpu_deviceInitialize(WebGPU_Device *device_ptr, WebGPU_Instance *instance_ptr, WGPUAdapter adapter, WGPUDevice device, WGPUQueue queue)
{
	assert(device_ptr);
	assert(instance_ptr);
	assert(adapter);
	assert(device);
	assert(queue);

	// vtable
	device_ptr->vtbl = &device_vtbl;
	device_ptr->instance = instance_ptr;

	// data
	device_ptr->adapter = adapter;
	device_ptr->device = device;
	device_ptr->lost = 0;

	WGPUSupportedLimits supported_limits = {0};
	wgpuDeviceGetLimits(device, &supported_limits);
	device_ptr->limits = supported_limits.limits;

	// bump
	opal_bumpInitialize(&device_ptr->bump, 256);

	// pools
	opal_poolInitialize(&device_ptr->queues, sizeof(WebGPU_Queue), 32);
	opal_poolInitialize(&device_ptr->semaphores, sizeof(WebGPU_Semaphore), 32);
	opal_poolInitialize(&device_ptr->fences, sizeof(WebGPU_Fence), 32);
	opal_poolInitialize(&device_ptr->buffers, sizeof(WebGPU_Buffer), 32);
	opal_poolInitialize(&device_ptr->textures, sizeof(WebGPU_Texture), 32);
	opal_poolInitialize(&device_ptr->texture_views, sizeof(WebGPU_TextureView), 32);
	opal_poolInitialize(&device_ptr->samplers, sizeof(WebGPU_Sampler), 32);
	opal_poolInitialize(&device_ptr->command_allocators, sizeof(WebGPU_CommandAllocator), 32);
	opal_poolInitialize(&device_ptr->command_buffers, sizeof(WebGPU_CommandBuffer), 32);
	opal_poolInitialize(&device_ptr->shaders, sizeof(WebGPU_Shader), 32);
	opal_poolInitialize(&device_ptr->descriptor_heaps, sizeof(WebGPU_DescriptorHeap), 32);
	opal_poolInitialize(&device_ptr->descriptor_set_layouts, sizeof(WebGPU_DescriptorSetLayout), 32);
	opal_poolInitialize(&device_ptr->descriptor_sets, sizeof(WebGPU_DescriptorSet), 32);
	opal_poolInitialize(&device_ptr->pipeline_layouts, sizeof(WebGPU_PipelineLayout), 32);
	opal_poolInitialize(&device_ptr->graphics_pipelines, sizeof(WebGPU_GraphicsPipeline), 32);
	opal_poolInitialize(&device_ptr->compute_pipelines, sizeof(WebGPU_ComputePipeline), 32);
	opal_poolInitialize(&device_ptr->swapchains, sizeof(WebGPU_Swapchain), 32);

	// queues
	{
		WebGPU_QueueSubmitRequest *info = (WebGPU_QueueSubmitRequest *)malloc(sizeof(WebGPU_QueueSubmitRequest));
		assert(info);

		info->device = (Opal_Device)device_ptr;

		WebGPU_Queue result = {0};
		result.queue = queue;
		result.submit_info = info;
		opal_ringInitialize(&result.submit_ring, 1024);
		assert(result.submit_ring.data);

		info->queue = (Opal_Queue)opal_poolAddElement(&device_ptr->queues, &result);
		device_ptr->queue = info->queue;
	}

	return OPAL_SUCCESS;
}
