#include "opal_internal.h"

#include <assert.h>
#include <string.h>

/*
 */
typedef struct Opal_InstanceInternal_t
{
	Opal_InstanceTable *vtbl;
} Opal_InstanceInternal;

typedef struct Opal_DeviceInternal_t
{
	Opal_DeviceTable *vtbl;
} Opal_DeviceInternal;

/*
 */
Opal_Result opalCreateInstance(Opal_Api api, const Opal_InstanceDesc *desc, Opal_Instance *instance)
{
	switch (api)
	{
		case OPAL_API_VULKAN: return vulkan_opalCreateInstance(desc, instance);
		case OPAL_API_DIRECTX12: return directx12_opalCreateInstance(desc, instance);
		case OPAL_API_METAL: return metal_opalCreateInstance(desc, instance);
		case OPAL_API_WEBGPU: return webgpu_opalCreateInstance(desc, instance);
		case OPAL_API_NULL: return null_opalCreateInstance(desc, instance);

		case OPAL_API_AUTO:
		{
			Opal_Result result = OPAL_NOT_SUPPORTED;

#if OPAL_BACKEND_DIRECTX12
			if (result != OPAL_SUCCESS)
				result = directx12_opalCreateInstance(desc, instance);
#endif

#if OPAL_BACKEND_VULKAN
			if (result != OPAL_SUCCESS)
				result = vulkan_opalCreateInstance(desc, instance);
#endif

#if OPAL_BACKEND_METAL
			if (result != OPAL_SUCCESS)
				result = metal_opalCreateInstance(desc, instance);
#endif

#if OPAL_BACKEND_WEBGPU
			if (result != OPAL_SUCCESS)
				result = webgpu_opalCreateInstance(desc, instance);
#endif

			return result;
		}

		default: return OPAL_NOT_SUPPORTED;
	}
}

Opal_Result opalGetInstanceTable(Opal_Instance instance, Opal_InstanceTable *instance_table)
{
	if (instance == OPAL_NULL_HANDLE)
		return OPAL_INVALID_INSTANCE;

	if (instance_table == NULL)
		return OPAL_INVALID_OUTPUT_ARGUMENT;

	Opal_InstanceInternal *ptr = (Opal_InstanceInternal *)instance;
	assert(ptr->vtbl);

	memcpy(instance_table, ptr->vtbl, sizeof(Opal_InstanceTable));
	return OPAL_SUCCESS;
}

Opal_Result opalGetDeviceTable(Opal_Device device, Opal_DeviceTable *device_table)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	if (device_table == NULL)
		return OPAL_INVALID_OUTPUT_ARGUMENT;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)device;
	assert(ptr->vtbl);

	memcpy(device_table, ptr->vtbl, sizeof(Opal_DeviceTable));
	return OPAL_SUCCESS;
}

/*
 */
Opal_Result opalEnumerateDevices(Opal_Instance instance, uint32_t *device_count, Opal_DeviceInfo *infos)
{
	if (instance == OPAL_NULL_HANDLE)
		return OPAL_INVALID_INSTANCE;

	Opal_InstanceInternal *ptr = (Opal_InstanceInternal *)instance;
	assert(ptr->vtbl);
	assert(ptr->vtbl->enumerateDevices);

	return ptr->vtbl->enumerateDevices(instance, device_count, infos);
}

/*
 */
Opal_Result opalCreateSurface(Opal_Instance instance, void *handle, Opal_Surface *surface)
{
	if (instance == OPAL_NULL_HANDLE)
		return OPAL_INVALID_INSTANCE;

	Opal_InstanceInternal *ptr = (Opal_InstanceInternal *)instance;
	assert(ptr->vtbl);
	assert(ptr->vtbl->createSurface);

	return ptr->vtbl->createSurface(instance, handle, surface);
}

Opal_Result opalCreateDevice(Opal_Instance instance, uint32_t index, Opal_Device *device)
{
	if (instance == OPAL_NULL_HANDLE)
		return OPAL_INVALID_INSTANCE;

	Opal_InstanceInternal *ptr = (Opal_InstanceInternal *)instance;
	assert(ptr->vtbl);
	assert(ptr->vtbl->createDevice);

	return ptr->vtbl->createDevice(instance, index, device);
}

Opal_Result opalCreateDefaultDevice(Opal_Instance instance, Opal_DeviceHint hint, Opal_Device *device)
{
	if (instance == OPAL_NULL_HANDLE)
		return OPAL_INVALID_INSTANCE;

	Opal_InstanceInternal *ptr = (Opal_InstanceInternal *)instance;
	assert(ptr->vtbl);
	assert(ptr->vtbl->createDefaultDevice);

	return ptr->vtbl->createDefaultDevice(instance, hint, device);
}

/*
 */
Opal_Result opalDestroySurface(Opal_Instance instance, Opal_Surface surface)
{
	if (instance == OPAL_NULL_HANDLE)
		return OPAL_INVALID_INSTANCE;

	Opal_InstanceInternal *ptr = (Opal_InstanceInternal *)instance;
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroySurface);

	return ptr->vtbl->destroySurface(instance, surface);
}

Opal_Result opalDestroyInstance(Opal_Instance instance)
{
	if (instance == OPAL_NULL_HANDLE)
		return OPAL_INVALID_INSTANCE;

	Opal_InstanceInternal *ptr = (Opal_InstanceInternal *)instance;
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyInstance);

	return ptr->vtbl->destroyInstance(instance);
}

/*
 */
Opal_Result opalGetDeviceInfo(Opal_Device device, Opal_DeviceInfo *info)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->getDeviceInfo);

	return ptr->vtbl->getDeviceInfo(device, info);
}

Opal_Result opalGetDeviceQueue(Opal_Device device, Opal_DeviceEngineType engine_type, uint32_t index, Opal_Queue *queue)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->getDeviceQueue);

	return ptr->vtbl->getDeviceQueue(device, engine_type, index, queue);
}

Opal_Result opalGetAccelerationStructurePrebuildInfo(Opal_Device device, const Opal_AccelerationStructureBuildDesc *desc, Opal_AccelerationStructurePrebuildInfo *info)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->getAccelerationStructurePrebuildInfo);

	return ptr->vtbl->getAccelerationStructurePrebuildInfo(device, desc, info);
}

Opal_Result opalGetBufferTextureLayout(Opal_Device device, Opal_TextureFormat format, uint32_t plane, Opal_Extent3D size, uint32_t layer_count, Opal_BufferTextureLayout *layout)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->getBufferTextureLayout);

	return ptr->vtbl->getBufferTextureLayout(device, format, plane, size, layer_count, layout);
}

Opal_Result opalGetSupportedSurfaceFormats(Opal_Device device, Opal_Surface surface, uint32_t *num_formats, Opal_SurfaceFormat *formats)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->getSupportedSurfaceFormats);

	return ptr->vtbl->getSupportedSurfaceFormats(device, surface, num_formats, formats);
}

Opal_Result opalGetSupportedPresentModes(Opal_Device device, Opal_Surface surface, uint32_t *num_present_modes, Opal_PresentMode *present_modes)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->getSupportedPresentModes);

	return ptr->vtbl->getSupportedPresentModes(device, surface, num_present_modes, present_modes);
}

Opal_Result opalGetPreferredSurfaceFormat(Opal_Device device, Opal_Surface surface, Opal_SurfaceFormat *format)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->getPreferredSurfaceFormat);

	return ptr->vtbl->getPreferredSurfaceFormat(device, surface, format);
}

Opal_Result opalGetPreferredSurfacePresentMode(Opal_Device device, Opal_Surface surface, Opal_PresentMode *present_mode)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->getPreferredSurfacePresentMode);

	return ptr->vtbl->getPreferredSurfacePresentMode(device, surface, present_mode);
}

/*
 */
Opal_Result opalCreateSemaphore(Opal_Device device, const Opal_SemaphoreDesc *desc, Opal_Semaphore *semaphore)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createSemaphore);

	return ptr->vtbl->createSemaphore(device, desc, semaphore);
}

Opal_Result opalCreateFence(Opal_Device device, Opal_Fence *fence)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createFence);

	return ptr->vtbl->createFence(device, fence);
}

Opal_Result opalCreateBuffer(Opal_Device device, const Opal_BufferDesc *desc, Opal_Buffer *buffer)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createBuffer);

	return ptr->vtbl->createBuffer(device, desc, buffer);
}

Opal_Result opalCreateTexture(Opal_Device device, const Opal_TextureDesc *desc, Opal_Texture *texture)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createTexture);

	return ptr->vtbl->createTexture(device, desc, texture);
}

Opal_Result opalCreateTextureView(Opal_Device device, const Opal_TextureViewDesc *desc, Opal_TextureView *texture_view)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createTextureView);

	return ptr->vtbl->createTextureView(device, desc, texture_view);
}

Opal_Result opalCreateSampler(Opal_Device device, const Opal_SamplerDesc *desc, Opal_Sampler *sampler)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createSampler);

	return ptr->vtbl->createSampler(device, desc, sampler);
}

Opal_Result opalCreateAccelerationStructure(Opal_Device device, const Opal_AccelerationStructureDesc *desc, Opal_AccelerationStructure *acceleration_structure)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createAccelerationStructure);

	return ptr->vtbl->createAccelerationStructure(device, desc, acceleration_structure);
}

Opal_Result opalCreateShaderBindingTable(Opal_Device device, Opal_RaytracePipeline pipeline, Opal_ShaderBindingTable *shader_binding_table)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createShaderBindingTable);

	return ptr->vtbl->createShaderBindingTable(device, pipeline, shader_binding_table);
}

Opal_Result opalCreateCommandAllocator(Opal_Device device, Opal_Queue queue, Opal_CommandAllocator *command_allocator)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createCommandAllocator);

	return ptr->vtbl->createCommandAllocator(device, queue, command_allocator);
}

Opal_Result opalCreateCommandBuffer(Opal_Device device, Opal_CommandAllocator command_allocator, Opal_CommandBuffer *command_buffer)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createCommandBuffer);

	return ptr->vtbl->createCommandBuffer(device, command_allocator, command_buffer);
}

Opal_Result opalCreateShader(Opal_Device device, const Opal_ShaderDesc *desc, Opal_Shader *shader)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createShader);

	return ptr->vtbl->createShader(device, desc, shader);
}

Opal_Result opalCreateDescriptorHeap(Opal_Device device, const Opal_DescriptorHeapDesc *desc, Opal_DescriptorHeap *descriptor_buffer)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createDescriptorHeap);

	return ptr->vtbl->createDescriptorHeap(device, desc, descriptor_buffer);
}

Opal_Result opalCreateDescriptorSetLayout(Opal_Device device, const Opal_DescriptorSetLayoutDesc *desc, Opal_DescriptorSetLayout *descriptor_set_layout)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createDescriptorSetLayout);

	return ptr->vtbl->createDescriptorSetLayout(device, desc, descriptor_set_layout);
}

Opal_Result opalCreatePipelineLayout(Opal_Device device, const Opal_PipelineLayoutDesc *desc, Opal_PipelineLayout *pipeline_layout)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createPipelineLayout);

	return ptr->vtbl->createPipelineLayout(device, desc, pipeline_layout);
}

Opal_Result opalCreateGraphicsPipeline(Opal_Device device, const Opal_GraphicsPipelineDesc *desc, Opal_GraphicsPipeline *pipeline)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createGraphicsPipeline);

	return ptr->vtbl->createGraphicsPipeline(device, desc, pipeline);
}

Opal_Result opalCreateMeshletPipeline(Opal_Device device, const Opal_MeshletPipelineDesc *desc, Opal_GraphicsPipeline *pipeline)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createMeshletPipeline);

	return ptr->vtbl->createMeshletPipeline(device, desc, pipeline);
}

Opal_Result opalCreateComputePipeline(Opal_Device device, const Opal_ComputePipelineDesc *desc, Opal_ComputePipeline *pipeline)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createComputePipeline);

	return ptr->vtbl->createComputePipeline(device, desc, pipeline);
}

Opal_Result opalCreateRaytracePipeline(Opal_Device device, const Opal_RaytracePipelineDesc *desc, Opal_RaytracePipeline *pipeline)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createRaytracePipeline);

	return ptr->vtbl->createRaytracePipeline(device, desc, pipeline);
}

Opal_Result opalCreateSwapchain(Opal_Device device, const Opal_SwapchainDesc *desc, Opal_Swapchain *swapchain)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->createSwapchain);

	return ptr->vtbl->createSwapchain(device, desc, swapchain);
}

/*
 */
Opal_Result opalDestroySemaphore(Opal_Device device, Opal_Semaphore semaphore)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroySemaphore);

	return ptr->vtbl->destroySemaphore(device, semaphore);
}

Opal_Result opalDestroyFence(Opal_Device device, Opal_Fence fence)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyFence);

	return ptr->vtbl->destroyFence(device, fence);
}

Opal_Result opalDestroyBuffer(Opal_Device device, Opal_Buffer buffer)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyBuffer);

	return ptr->vtbl->destroyBuffer(device, buffer);
}

Opal_Result opalDestroyTexture(Opal_Device device, Opal_Texture texture)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyTexture);

	return ptr->vtbl->destroyTexture(device, texture);
}

Opal_Result opalDestroyTextureView(Opal_Device device, Opal_TextureView texture_view)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyTextureView);

	return ptr->vtbl->destroyTextureView(device, texture_view);
}

Opal_Result opalDestroySampler(Opal_Device device, Opal_Sampler sampler)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroySampler);

	return ptr->vtbl->destroySampler(device, sampler);
}

Opal_Result opalDestroyAccelerationStructure(Opal_Device device, Opal_AccelerationStructure acceleration_structure)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyAccelerationStructure);

	return ptr->vtbl->destroyAccelerationStructure(device, acceleration_structure);
}

Opal_Result opalDestroyShaderBindingTable(Opal_Device device, Opal_ShaderBindingTable shader_binding_table)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyShaderBindingTable);

	return ptr->vtbl->destroyShaderBindingTable(device, shader_binding_table);
}

Opal_Result opalDestroyCommandAllocator(Opal_Device device, Opal_CommandAllocator command_allocator)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyCommandAllocator);

	return ptr->vtbl->destroyCommandAllocator(device, command_allocator);
}

Opal_Result opalDestroyCommandBuffer(Opal_Device device, Opal_CommandBuffer command_buffer)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyCommandBuffer);

	return ptr->vtbl->destroyCommandBuffer(device, command_buffer);
}

Opal_Result opalDestroyShader(Opal_Device device, Opal_Shader shader)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyShader);

	return ptr->vtbl->destroyShader(device, shader);
}

Opal_Result opalDestroyDescriptorHeap(Opal_Device device, Opal_DescriptorHeap descriptor_buffer)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyDescriptorHeap);

	return ptr->vtbl->destroyDescriptorHeap(device, descriptor_buffer);
}

Opal_Result opalDestroyDescriptorSetLayout(Opal_Device device, Opal_DescriptorSetLayout descriptor_set_layout)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyDescriptorSetLayout);

	return ptr->vtbl->destroyDescriptorSetLayout(device, descriptor_set_layout);
}

Opal_Result opalDestroyPipelineLayout(Opal_Device device, Opal_PipelineLayout pipeline_layout)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyPipelineLayout);

	return ptr->vtbl->destroyPipelineLayout(device, pipeline_layout);
}

Opal_Result opalDestroyGraphicsPipeline(Opal_Device device, Opal_GraphicsPipeline pipeline)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyGraphicsPipeline);

	return ptr->vtbl->destroyGraphicsPipeline(device, pipeline);
}

Opal_Result opalDestroyComputePipeline(Opal_Device device, Opal_ComputePipeline pipeline)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyComputePipeline);

	return ptr->vtbl->destroyComputePipeline(device, pipeline);
}

Opal_Result opalDestroyRaytracePipeline(Opal_Device device, Opal_RaytracePipeline pipeline)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyRaytracePipeline);

	return ptr->vtbl->destroyRaytracePipeline(device, pipeline);
}

Opal_Result opalDestroySwapchain(Opal_Device device, Opal_Swapchain swapchain)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroySwapchain);

	return ptr->vtbl->destroySwapchain(device, swapchain);
}

Opal_Result opalDestroyDevice(Opal_Device device)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->destroyDevice);

	return ptr->vtbl->destroyDevice(device);
}

/*
 */
Opal_Result opalBuildShaderBindingTable(Opal_Device device, Opal_ShaderBindingTable shader_binding_table, const Opal_ShaderBindingTableBuildDesc *desc)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->buildShaderBindingTable);

	return ptr->vtbl->buildShaderBindingTable(device, shader_binding_table, desc);
}

Opal_Result opalBuildAccelerationStructureInstanceBuffer(Opal_Device device, const Opal_AccelerationStructureInstanceBufferBuildDesc *desc)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->buildAccelerationStructureInstanceBuffer);

	return ptr->vtbl->buildAccelerationStructureInstanceBuffer(device, desc);
}

Opal_Result opalResetCommandAllocator(Opal_Device device, Opal_CommandAllocator command_allocator)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->resetCommandAllocator);

	return ptr->vtbl->resetCommandAllocator(device, command_allocator);
}

Opal_Result opalAllocateDescriptorSet(Opal_Device device, const Opal_DescriptorSetAllocationDesc *desc, Opal_DescriptorSet *descriptor_set)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->allocateDescriptorSet);

	return ptr->vtbl->allocateDescriptorSet(device, desc, descriptor_set);
}

Opal_Result opalFreeDescriptorSet(Opal_Device device, Opal_DescriptorSet descriptor_set)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->freeDescriptorSet);

	return ptr->vtbl->freeDescriptorSet(device, descriptor_set);
}

Opal_Result opalMapBuffer(Opal_Device device, Opal_Buffer buffer, void **mapped_ptr)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->mapBuffer);

	return ptr->vtbl->mapBuffer(device, buffer, mapped_ptr);
}

Opal_Result opalUnmapBuffer(Opal_Device device, Opal_Buffer buffer)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->unmapBuffer);

	return ptr->vtbl->unmapBuffer(device, buffer);
}

Opal_Result opalWriteBuffer(Opal_Device device, Opal_Buffer buffer, uint64_t offset, const void *data, uint64_t size)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->writeBuffer);

	return ptr->vtbl->writeBuffer(device, buffer, offset, data, size);
}

Opal_Result opalUpdateDescriptorSet(Opal_Device device, Opal_DescriptorSet descriptor_set, uint32_t num_entries, const Opal_DescriptorSetEntry *entries)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->updateDescriptorSet);

	return ptr->vtbl->updateDescriptorSet(device, descriptor_set, num_entries, entries);
}

Opal_Result opalBeginCommandBuffer(Opal_Device device, Opal_CommandBuffer command_buffer)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->beginCommandBuffer);

	return ptr->vtbl->beginCommandBuffer(device, command_buffer);
}

Opal_Result opalEndCommandBuffer(Opal_Device device, Opal_CommandBuffer command_buffer)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->endCommandBuffer);

	return ptr->vtbl->endCommandBuffer(device, command_buffer);
}

Opal_Result opalQuerySemaphore(Opal_Device device, Opal_Semaphore semaphore, uint64_t *value)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->querySemaphore);

	return ptr->vtbl->querySemaphore(device, semaphore, value);
}

Opal_Result opalSignalSemaphore(Opal_Device device, Opal_Semaphore semaphore, uint64_t value)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->signalSemaphore);

	return ptr->vtbl->signalSemaphore(device, semaphore, value);
}

Opal_Result opalWaitSemaphore(Opal_Device device, Opal_Semaphore semaphore, uint64_t value, uint64_t timeout_milliseconds)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->waitSemaphore);

	return ptr->vtbl->waitSemaphore(device, semaphore, value, timeout_milliseconds);
}

Opal_Result opalWaitQueue(Opal_Device device, Opal_Queue queue)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->waitQueue);

	return ptr->vtbl->waitQueue(device, queue);
}

Opal_Result opalWaitIdle(Opal_Device device)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->waitIdle);

	return ptr->vtbl->waitIdle(device);
}

Opal_Result opalSubmit(Opal_Device device, Opal_Queue queue, const Opal_SubmitDesc *desc)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->submit);

	return ptr->vtbl->submit(device, queue, desc);
}

Opal_Result opalAcquire(Opal_Device device, Opal_Swapchain swapchain, Opal_Texture *texture, Opal_TextureView *texture_view)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->acquire);

	return ptr->vtbl->acquire(device, swapchain, texture, texture_view);
}

Opal_Result opalPresent(Opal_Device device, Opal_Swapchain swapchain)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->present);

	return ptr->vtbl->present(device, swapchain);
}

/*
 */
Opal_Result opalCmdSetDescriptorHeap(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_DescriptorHeap descriptor_heap)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdSetDescriptorHeap);

	return ptr->vtbl->cmdSetDescriptorHeap(device, command_buffer, descriptor_heap);
}

Opal_Result opalCmdBeginGraphicsPass(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_FramebufferDesc *desc, const Opal_PassBarriersDesc *barriers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdBeginGraphicsPass);

	return ptr->vtbl->cmdBeginGraphicsPass(device, command_buffer, desc, barriers);
}

Opal_Result opalCmdGraphicsSetPipelineLayout(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdGraphicsSetPipelineLayout);

	return ptr->vtbl->cmdGraphicsSetPipelineLayout(device, command_buffer, pipeline_layout);
}

Opal_Result opalCmdGraphicsSetPipeline(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_GraphicsPipeline pipeline)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdGraphicsSetPipeline);

	return ptr->vtbl->cmdGraphicsSetPipeline(device, command_buffer, pipeline);
}

Opal_Result opalCmdGraphicsSetDescriptorSet(Opal_Device device, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdGraphicsSetDescriptorSet);

	return ptr->vtbl->cmdGraphicsSetDescriptorSet(device, command_buffer, index, descriptor_set);
}

Opal_Result opalCmdGraphicsSetDynamicDescriptorSet(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdGraphicsSetDynamicDescriptorSet);

	return ptr->vtbl->cmdGraphicsSetDynamicDescriptorSet(device, command_buffer, descriptor_set, num_dynamic_offsets, dynamic_offsets);
}

Opal_Result opalCmdGraphicsSetVertexBuffers(Opal_Device device, Opal_CommandBuffer command_buffer, uint32_t first_index, uint32_t num_vertex_buffers, const Opal_VertexBufferView *vertex_buffers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdGraphicsSetVertexBuffers);

	return ptr->vtbl->cmdGraphicsSetVertexBuffers(device, command_buffer, first_index, num_vertex_buffers, vertex_buffers);
}

Opal_Result opalCmdGraphicsSetIndexBuffer(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_IndexBufferView index_buffer)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdGraphicsSetIndexBuffer);

	return ptr->vtbl->cmdGraphicsSetIndexBuffer(device, command_buffer, index_buffer);
}

Opal_Result opalCmdGraphicsSetViewport(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_Viewport viewport)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdGraphicsSetViewport);

	return ptr->vtbl->cmdGraphicsSetViewport(device, command_buffer, viewport);
}

Opal_Result opalCmdGraphicsSetScissor(Opal_Device device, Opal_CommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdGraphicsSetScissor);

	return ptr->vtbl->cmdGraphicsSetScissor(device, command_buffer, x, y, width, height);
}

Opal_Result opalCmdGraphicsDraw(Opal_Device device, Opal_CommandBuffer command_buffer, uint32_t num_vertices, uint32_t num_instances, uint32_t base_vertex, uint32_t base_instance)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdGraphicsDraw);

	return ptr->vtbl->cmdGraphicsDraw(device, command_buffer, num_vertices, num_instances, base_vertex, base_instance);
}

Opal_Result opalCmdGraphicsDrawIndexed(Opal_Device device, Opal_CommandBuffer command_buffer, uint32_t num_indices, uint32_t num_instances, uint32_t base_index, int32_t vertex_offset, uint32_t base_instance)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdGraphicsDrawIndexed);

	return ptr->vtbl->cmdGraphicsDrawIndexed(device, command_buffer, num_indices, num_instances, base_index, vertex_offset, base_instance);
}

Opal_Result opalCmdGraphicsMeshletDispatch(Opal_Device device, Opal_CommandBuffer command_buffer, uint32_t num_threadgroups_x, uint32_t num_threadgroups_y, uint32_t num_threadgroups_z)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdGraphicsMeshletDispatch);

	return ptr->vtbl->cmdGraphicsMeshletDispatch(device, command_buffer, num_threadgroups_x, num_threadgroups_y, num_threadgroups_z);
}

Opal_Result opalCmdEndGraphicsPass(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdEndGraphicsPass);

	return ptr->vtbl->cmdEndGraphicsPass(device, command_buffer, barriers);
}

Opal_Result opalCmdBeginComputePass(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdBeginComputePass);

	return ptr->vtbl->cmdBeginComputePass(device, command_buffer, barriers);
}

Opal_Result opalCmdComputeSetPipelineLayout(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdComputeSetPipelineLayout);

	return ptr->vtbl->cmdComputeSetPipelineLayout(device, command_buffer, pipeline_layout);
}

Opal_Result opalCmdComputeSetPipeline(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_ComputePipeline pipeline)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdComputeSetPipeline);

	return ptr->vtbl->cmdComputeSetPipeline(device, command_buffer, pipeline);
}

Opal_Result opalCmdComputeSetDescriptorSet(Opal_Device device, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdComputeSetDescriptorSet);

	return ptr->vtbl->cmdComputeSetDescriptorSet(device, command_buffer, index, descriptor_set);
}

Opal_Result opalCmdComputeSetDynamicDescriptorSet(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdComputeSetDynamicDescriptorSet);

	return ptr->vtbl->cmdComputeSetDynamicDescriptorSet(device, command_buffer, descriptor_set, num_dynamic_offsets, dynamic_offsets);
}

Opal_Result opalCmdComputeMemoryBarrier(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_MemoryBarrierDesc *barriers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdComputeMemoryBarrier);

	return ptr->vtbl->cmdComputeMemoryBarrier(device, command_buffer, barriers);
}

Opal_Result opalCmdComputeDispatch(Opal_Device device, Opal_CommandBuffer command_buffer, uint32_t num_threadgroups_x, uint32_t num_threadgroups_y, uint32_t num_threadgroups_z)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdComputeDispatch);

	return ptr->vtbl->cmdComputeDispatch(device, command_buffer, num_threadgroups_x, num_threadgroups_y, num_threadgroups_z);
}

Opal_Result opalCmdEndComputePass(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdEndComputePass);

	return ptr->vtbl->cmdEndComputePass(device, command_buffer, barriers);
}

Opal_Result opalCmdBeginRaytracePass(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdBeginRaytracePass);

	return ptr->vtbl->cmdBeginRaytracePass(device, command_buffer, barriers);
}

Opal_Result opalCmdRaytraceSetPipelineLayout(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdRaytraceSetPipelineLayout);

	return ptr->vtbl->cmdRaytraceSetPipelineLayout(device, command_buffer, pipeline_layout);
}

Opal_Result opalCmdRaytraceSetPipeline(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_ComputePipeline pipeline)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdRaytraceSetPipeline);

	return ptr->vtbl->cmdRaytraceSetPipeline(device, command_buffer, pipeline);
}

Opal_Result opalCmdRaytraceSetDescriptorSet(Opal_Device device, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdRaytraceSetDescriptorSet);

	return ptr->vtbl->cmdRaytraceSetDescriptorSet(device, command_buffer, index, descriptor_set);
}

Opal_Result opalCmdRaytraceSetDynamicDescriptorSet(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdRaytraceSetDynamicDescriptorSet);

	return ptr->vtbl->cmdRaytraceSetDynamicDescriptorSet(device, command_buffer, descriptor_set, num_dynamic_offsets, dynamic_offsets);
}

Opal_Result opalCmdRaytraceSetShaderBindingTable(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_ShaderBindingTable shader_binding_table)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdRaytraceSetShaderBindingTable);

	return ptr->vtbl->cmdRaytraceSetShaderBindingTable(device, command_buffer, shader_binding_table);
}

Opal_Result opalCmdRaytraceMemoryBarrier(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_MemoryBarrierDesc *barriers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdRaytraceMemoryBarrier);

	return ptr->vtbl->cmdRaytraceMemoryBarrier(device, command_buffer, barriers);
}

Opal_Result opalCmdRaytraceDispatch(Opal_Device device, Opal_CommandBuffer command_buffer, uint32_t width, uint32_t height, uint32_t depth)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdRaytraceDispatch);

	return ptr->vtbl->cmdRaytraceDispatch(device, command_buffer, width, height, depth);
}

Opal_Result opalCmdEndRaytracePass(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdEndRaytracePass);

	return ptr->vtbl->cmdEndRaytracePass(device, command_buffer, barriers);
}

Opal_Result opalCmdBeginCopyPass(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdBeginCopyPass);

	return ptr->vtbl->cmdBeginCopyPass(device, command_buffer, barriers);
}

Opal_Result opalCmdCopyBufferToBuffer(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_Buffer src_buffer, uint64_t src_offset, Opal_Buffer dst_buffer, uint64_t dst_offset, uint64_t size)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdCopyBufferToBuffer);

	return ptr->vtbl->cmdCopyBufferToBuffer(device, command_buffer, src_buffer, src_offset, dst_buffer, dst_offset, size);
}

Opal_Result opalCmdCopyBufferToTexture(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_BufferTextureRegion src, Opal_TextureRegion dst, Opal_Extent3D size)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdCopyBufferToTexture);

	return ptr->vtbl->cmdCopyBufferToTexture(device, command_buffer, src, dst, size);
}

Opal_Result opalCmdCopyTextureToBuffer(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_TextureRegion src, Opal_BufferTextureRegion dst, Opal_Extent3D size)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdCopyTextureToBuffer);

	return ptr->vtbl->cmdCopyTextureToBuffer(device, command_buffer, src, dst, size);
}

Opal_Result opalCmdCopyTextureToTexture(Opal_Device device, Opal_CommandBuffer command_buffer, Opal_TextureRegion src, Opal_TextureRegion dst, Opal_Extent3D size)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdCopyTextureToTexture);

	return ptr->vtbl->cmdCopyTextureToTexture(device, command_buffer, src, dst, size);
}

Opal_Result opalCmdEndCopyPass(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdEndCopyPass);

	return ptr->vtbl->cmdEndCopyPass(device, command_buffer, barriers);
}

Opal_Result opalCmdBeginAccelerationStructurePass(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdBeginAccelerationStructurePass);

	return ptr->vtbl->cmdBeginAccelerationStructurePass(device, command_buffer, barriers);
}

Opal_Result opalCmdAccelerationStructureBuild(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_AccelerationStructureBuildDesc *desc)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdAccelerationStructureBuild);

	return ptr->vtbl->cmdAccelerationStructureBuild(device, command_buffer, desc);
}

Opal_Result opalCmdAccelerationStructureCopy(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_AccelerationStructureCopyDesc *desc)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdAccelerationStructureCopy);

	return ptr->vtbl->cmdAccelerationStructureCopy(device, command_buffer, desc);
}

Opal_Result opalCmdEndAccelerationStructurePass(Opal_Device device, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	if (device == OPAL_NULL_HANDLE)
		return OPAL_INVALID_DEVICE;

	Opal_DeviceInternal *ptr = (Opal_DeviceInternal *)(device);
	assert(ptr->vtbl);
	assert(ptr->vtbl->cmdEndAccelerationStructurePass);

	return ptr->vtbl->cmdEndAccelerationStructurePass(device, command_buffer, barriers);
}
