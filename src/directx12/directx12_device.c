#include "directx12_internal.h"
#include "common/intrinsics.h"

#include <strsafe.h>
#include <assert.h>

/*
 */
static Opal_Result directx12_deviceDestroySwapchain(Opal_Device this, Opal_Swapchain swapchain);
static Opal_Result directx12_deviceMapBuffer(Opal_Device this, Opal_Buffer buffer, void **ptr);
static Opal_Result directx12_deviceUnmapBuffer(Opal_Device this, Opal_Buffer buffer);
static Opal_Result directx12_deviceFreeDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set);
static Opal_Result directx12_deviceUpdateDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set, uint32_t num_entries, const Opal_DescriptorSetEntry *entries);

/*
 */
static int directx12_compareDescriptorBindings(const void *d0, const void *d1)
{
	UINT b0 = ((const DirectX12_DescriptorInfo *)d0)->binding;
	UINT b1 = ((const DirectX12_DescriptorInfo *)d1)->binding;

	return (b0 > b1) - (b0 < b1);
}

static void __stdcall directx12_debugMessageCallback(D3D12_MESSAGE_CATEGORY category, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id, LPCSTR description, void *context)
{
	OPAL_UNUSED(category);

	const DirectX12_Instance *instance_ptr = (const DirectX12_Instance *)context;
	assert(instance_ptr);

	if (instance_ptr->callbacks.debug_message.function == NULL)
		return;

	uint32_t device_removal = (id == D3D12_MESSAGE_ID_DEVICE_REMOVAL_PROCESS_AT_FAULT);
	device_removal |= (id == D3D12_MESSAGE_ID_DEVICE_REMOVAL_PROCESS_POSSIBLY_AT_FAULT);
	device_removal |= (id == D3D12_MESSAGE_ID_DEVICE_REMOVAL_PROCESS_NOT_AT_FAULT);

	if (severity > D3D12_MESSAGE_SEVERITY_WARNING && !device_removal)
		return;

	Opal_DebugMessageSeverity opal_severity = OPAL_DEBUG_MESSAGE_SEVERITY_WARNING;
	Opal_DebugMessageType opal_type = OPAL_DEBUG_MESSAGE_TYPE_VALIDATION;

	if (severity != D3D12_MESSAGE_SEVERITY_WARNING)
		opal_severity = OPAL_DEBUG_MESSAGE_SEVERITY_ERROR;

	if (device_removal)
	{
		opal_severity = OPAL_DEBUG_MESSAGE_SEVERITY_ERROR;
		opal_type = OPAL_DEBUG_MESSAGE_TYPE_GENERAL;
	}

	Opal_DebugMessage opal_message = {0};
	opal_message.severity = opal_severity;
	opal_message.type = opal_type;
	opal_message.id = (int32_t)id;
	opal_message.id_name = NULL;
	opal_message.text = description;

	instance_ptr->callbacks.debug_message.function(&opal_message, instance_ptr->callbacks.debug_message.user_data);
}

static void directx12_flushDebugMessages(DirectX12_Device *device_ptr)
{
	assert(device_ptr);

	if (device_ptr->info_queue == NULL)
		return;

	if (device_ptr->info_queue1 != NULL)
	{
		ID3D12InfoQueue1_ClearStoredMessages(device_ptr->info_queue1);
		return;
	}

	// NOTE: one D3D12_MESSAGE for the header + room for a description of up to 4096 bytes (the debug layer cuts longer ones)
	D3D12_MESSAGE storage[1 + (4096 + sizeof(D3D12_MESSAGE) - 1) / sizeof(D3D12_MESSAGE)];

	UINT64 num_messages = ID3D12InfoQueue_GetNumStoredMessagesAllowedByRetrievalFilter(device_ptr->info_queue);
	for (UINT64 i = 0; i < num_messages; ++i)
	{
		SIZE_T size = 0;
		if (!SUCCEEDED(ID3D12InfoQueue_GetMessage(device_ptr->info_queue, i, NULL, &size)))
			continue;

		if (size > sizeof(storage))
			continue;

		if (SUCCEEDED(ID3D12InfoQueue_GetMessage(device_ptr->info_queue, i, storage, &size)))
			directx12_debugMessageCallback(storage->Category, storage->Severity, storage->ID, storage->pDescription, device_ptr->instance);
	}

	ID3D12InfoQueue_ClearStoredMessages(device_ptr->info_queue);
}

static Opal_Result directx12_checkResult(DirectX12_Device *device_ptr, HRESULT hr)
{
	assert(device_ptr);

	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	if (FAILED(ID3D12Device_GetDeviceRemovedReason(device_ptr->device)))
	{
		device_ptr->lost = 1;

		directx12_flushDebugMessages(device_ptr);
		return OPAL_DEVICE_LOST;
	}

	if (SUCCEEDED(hr))
		return OPAL_SUCCESS;

	if (hr == E_OUTOFMEMORY)
		return OPAL_NO_MEMORY;

	return OPAL_DIRECTX12_ERROR;
}

static Opal_Result directx12_deviceAllocateMemory(DirectX12_Device *device_ptr, const DirectX12_AllocationDesc *desc, DirectX12_Allocation *allocation)
{
	assert(device_ptr);
	assert(desc);
	assert(desc->size > 0);
	assert(allocation);

	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_Allocator *allocator = &device_ptr->allocator;

	// resolve allocation type (suballocated or dedicated)
	uint32_t dedicated = (desc->hint == OPAL_ALLOCATION_HINT_PREFER_DEDICATED);
	const float heap_threshold = 0.7f;

	switch (desc->hint)
	{
		case OPAL_ALLOCATION_HINT_AUTO:
		{
			uint32_t too_big_for_heap = desc->size > allocator->heap_size * heap_threshold;
			dedicated = too_big_for_heap;
		}
		break;

		case OPAL_ALLOCATION_HINT_PREFER_HEAP:
		{
			uint32_t wont_fit_in_heap = desc->size > allocator->heap_size;
			dedicated = wont_fit_in_heap;
			break;
		}
	}

	Opal_Result opal_result = OPAL_NO_MEMORY;

	if (dedicated == 0)
		opal_result = directx12_allocatorAllocateMemory(device_ptr, desc, 0, allocation);

	if (opal_result == OPAL_NO_MEMORY)
		opal_result = directx12_allocatorAllocateMemory(device_ptr, desc, 1, allocation);

	if (opal_result == OPAL_NO_MEMORY)
		return directx12_checkResult(device_ptr, E_OUTOFMEMORY);

	return opal_result;
}

static Opal_Result directx12_createBuffer(DirectX12_Device *device_ptr, const D3D12_RESOURCE_DESC *buffer_info, D3D12_RESOURCE_STATES initial_state, Opal_AllocationMemoryType memory_type, Opal_AllocationHint hint, ID3D12Resource **d3d12_buffer, DirectX12_Allocation *allocation)
{
	assert(device_ptr);
	assert(buffer_info);
	assert(d3d12_buffer);
	assert(allocation);

	ID3D12Device *d3d12_device = device_ptr->device;

	D3D12_RESOURCE_ALLOCATION_INFO allocation_info = {0};
	ID3D12Device_GetResourceAllocationInfo(d3d12_device, &allocation_info, 0, 1, buffer_info);

	// fill allocation info
	DirectX12_AllocationDesc allocation_desc = {0};
	allocation_desc.size = allocation_info.SizeInBytes;
	allocation_desc.alignment = allocation_info.Alignment;
	allocation_desc.resource_type = DIRECTX12_RESOURCE_TYPE_BUFFER;
	allocation_desc.allocation_type = memory_type;
	allocation_desc.hint = hint;

	Opal_Result opal_result = directx12_deviceAllocateMemory(device_ptr, &allocation_desc, allocation);
	if (opal_result != OPAL_SUCCESS)
		return opal_result;

	assert(allocation->offset % allocation_info.Alignment == 0);

	HRESULT hr = ID3D12Device_CreatePlacedResource(d3d12_device, allocation->memory, allocation->offset, buffer_info, initial_state, NULL, &IID_ID3D12Resource, d3d12_buffer);
	if (!SUCCEEDED(hr))
	{
		directx12_allocatorFreeMemory(device_ptr, *allocation);
		return directx12_checkResult(device_ptr, hr);
	}

	return OPAL_SUCCESS;
}

static void directx12_cmdResourceBarrier(DirectX12_Device *device_ptr, DirectX12_CommandBuffer *command_buffer_ptr, const Opal_PassBarriersDesc *barriers)
{
	assert(device_ptr);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_NONE);
	assert(barriers);

	uint32_t num_barriers = 0;
	for (uint32_t i = 0; i < barriers->num_barriers; ++i)
	{
		const Opal_BarrierDesc *opal_barrier = &barriers->barriers[i];

		num_barriers += opal_barrier->num_buffer_transitions;

		for (uint32_t j = 0; j < opal_barrier->num_texture_transitions; ++j)
		{
			const Opal_TextureTransitionDesc *opal_transition = &opal_barrier->texture_transitions[j];

			DirectX12_Texture *texture_ptr = (DirectX12_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)opal_transition->texture);
			assert(texture_ptr);

			num_barriers += opal_transition->mip_count * opal_transition->layer_count * texture_ptr->plane_count;
		}
	}

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(D3D12_RESOURCE_BARRIER) * num_barriers);

	D3D12_RESOURCE_BARRIER *d3d12_barriers = (D3D12_RESOURCE_BARRIER *)(device_ptr->bump.data);
	memset(d3d12_barriers, 0, sizeof(D3D12_RESOURCE_BARRIER) * num_barriers);

	num_barriers = 0;
	for (uint32_t i = 0; i < barriers->num_barriers; ++i)
	{
		const Opal_BarrierDesc *opal_barrier = &barriers->barriers[i];

		D3D12_RESOURCE_BARRIER_FLAGS flags = 0;
		if (opal_barrier->fence != OPAL_NULL_HANDLE)
		{
			assert(opal_poolGetElement(&device_ptr->fences, (Opal_PoolHandle)opal_barrier->fence) != NULL);

			switch (opal_barrier->fence_op)
			{
				case OPAL_FENCE_OP_BEGIN: flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY; break;
				case OPAL_FENCE_OP_END: flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY; break;
			}
		}

		for (uint32_t j = 0; j < opal_barrier->num_buffer_transitions; ++j)
		{
			const Opal_BufferTransitionDesc *opal_transition = &opal_barrier->buffer_transitions[j];

			DirectX12_Buffer *buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)opal_transition->buffer);
			assert(buffer_ptr);

			D3D12_RESOURCE_STATES state_before = directx12_helperToBufferState(buffer_ptr->memory_type, buffer_ptr->usage, opal_transition->state_before);
			D3D12_RESOURCE_STATES state_after = directx12_helperToBufferState(buffer_ptr->memory_type, buffer_ptr->usage, opal_transition->state_after);

			if (state_before == state_after)
				continue;

			D3D12_RESOURCE_BARRIER *d3d12_barrier = &d3d12_barriers[num_barriers++];
			d3d12_barrier->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			d3d12_barrier->Transition.StateBefore = state_before;
			d3d12_barrier->Transition.StateAfter = state_after;
			d3d12_barrier->Transition.pResource = buffer_ptr->buffer;
			d3d12_barrier->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			d3d12_barrier->Flags = flags;
		}

		for (uint32_t j = 0; j < opal_barrier->num_texture_transitions; ++j)
		{
			const Opal_TextureTransitionDesc *opal_transition = &opal_barrier->texture_transitions[j];

			DirectX12_Texture *texture_ptr = (DirectX12_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)opal_transition->texture);
			assert(texture_ptr);
			assert(opal_transition->mip_count > 0);
			assert(opal_transition->layer_count > 0);
			assert(opal_transition->base_mip + opal_transition->mip_count <= texture_ptr->mip_count);
			assert(opal_transition->base_layer + opal_transition->layer_count <= texture_ptr->layer_count);

			D3D12_RESOURCE_STATES state_before = directx12_helperToTextureState(texture_ptr->opal_format, texture_ptr->usage, opal_transition->state_before);
			D3D12_RESOURCE_STATES state_after = directx12_helperToTextureState(texture_ptr->opal_format, texture_ptr->usage, opal_transition->state_after);

			if (state_before == state_after)
				continue;

			BOOL all_mips = opal_transition->base_mip == 0 && opal_transition->mip_count == texture_ptr->mip_count;
			BOOL all_layers = opal_transition->base_layer == 0 && opal_transition->layer_count == texture_ptr->layer_count;

			if (all_mips && all_layers)
			{
				D3D12_RESOURCE_BARRIER *d3d12_barrier = &d3d12_barriers[num_barriers++];
				d3d12_barrier->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				d3d12_barrier->Transition.StateBefore = state_before;
				d3d12_barrier->Transition.StateAfter = state_after;
				d3d12_barrier->Transition.pResource = texture_ptr->texture;
				d3d12_barrier->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
				d3d12_barrier->Flags = flags;

				continue;
			}

			for (uint32_t plane = 0; plane < texture_ptr->plane_count; ++plane)
			{
				for (uint32_t layer_index = 0; layer_index < opal_transition->layer_count; ++layer_index)
				{
					uint32_t layer = opal_transition->base_layer + opal_transition->base_layer;
					for (uint32_t mip_index = 0; mip_index < 0 + opal_transition->mip_count; ++mip_index)
					{
						uint32_t mip = opal_transition->base_mip + mip_index;

						D3D12_RESOURCE_BARRIER *d3d12_barrier = &d3d12_barriers[num_barriers++];
						d3d12_barrier->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						d3d12_barrier->Transition.StateBefore = state_before;
						d3d12_barrier->Transition.StateAfter = state_after;
						d3d12_barrier->Transition.pResource = texture_ptr->texture;
						d3d12_barrier->Transition.Subresource = directx12_helperToSubresourceIndex(mip, layer, plane, texture_ptr->mip_count, texture_ptr->layer_count);
						d3d12_barrier->Flags = flags;
					}
				}
			}
		}
	}

	if (num_barriers > 0)
		ID3D12GraphicsCommandList6_ResourceBarrier(command_buffer_ptr->list, num_barriers, d3d12_barriers);
}

static void directx12_cmdMemoryBarrier(DirectX12_Device *device_ptr, DirectX12_CommandBuffer *command_buffer_ptr, const Opal_MemoryBarrierDesc *barriers)
{
	assert(device_ptr);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass != DIRECTX12_PASS_TYPE_NONE);
	assert(barriers);

	uint32_t num_barriers = barriers->num_buffers + barriers->num_textures;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(D3D12_RESOURCE_BARRIER) * num_barriers);

	D3D12_RESOURCE_BARRIER *d3d12_barriers = (D3D12_RESOURCE_BARRIER *)(device_ptr->bump.data);
	memset(d3d12_barriers, 0, sizeof(D3D12_RESOURCE_BARRIER) * num_barriers);

	num_barriers = 0;
	for (uint32_t i = 0; i < barriers->num_buffers; ++i)
	{
		DirectX12_Buffer *buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)barriers->buffers[i]);
		assert(buffer_ptr);

		D3D12_RESOURCE_BARRIER *d3d12_barrier = &d3d12_barriers[num_barriers++];
		d3d12_barrier->Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		d3d12_barrier->UAV.pResource = buffer_ptr->buffer;
	}

	for (uint32_t i = 0; i < barriers->num_textures; ++i)
	{
		DirectX12_Texture *texture_ptr = (DirectX12_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)barriers->textures[i]);
		assert(texture_ptr);

		D3D12_RESOURCE_BARRIER *d3d12_barrier = &d3d12_barriers[num_barriers++];
		d3d12_barrier->Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		d3d12_barrier->UAV.pResource = texture_ptr->texture;
	}

	if (num_barriers > 0)
		ID3D12GraphicsCommandList6_ResourceBarrier(command_buffer_ptr->list, num_barriers, d3d12_barriers);
}

static void directx12_cmdSetDescriptorSet(DirectX12_Device *device_ptr, DirectX12_CommandBuffer *command_buffer_ptr, uint32_t index, Opal_DescriptorSet descriptor_set, int compute)
{
	assert(device_ptr);
	assert(command_buffer_ptr);

	DirectX12_PipelineLayout *pipeline_layout_ptr = (DirectX12_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)command_buffer_ptr->pipeline_layout);
	assert(pipeline_layout_ptr);
	assert(index * 2 < pipeline_layout_ptr->num_layout_table_offsets);

	DirectX12_DescriptorSet *descriptor_set_ptr = (DirectX12_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	ID3D12GraphicsCommandList6 *d3d12_list = command_buffer_ptr->list;

	// CBV SRV UAV descriptor table
	if (descriptor_set_ptr->resource_handle.ptr > 0)
	{
		uint32_t table_index = pipeline_layout_ptr->layout_table_offsets[index * 2 + 0];
		assert(table_index != UINT32_MAX);

		if (compute)
			ID3D12GraphicsCommandList6_SetComputeRootDescriptorTable(d3d12_list, table_index, descriptor_set_ptr->resource_handle);
		else
			ID3D12GraphicsCommandList6_SetGraphicsRootDescriptorTable(d3d12_list, table_index, descriptor_set_ptr->resource_handle);
	}

	// sampler descriptor table
	if (descriptor_set_ptr->sampler_handle.ptr > 0)
	{
		uint32_t table_index = pipeline_layout_ptr->layout_table_offsets[index * 2 + 1];
		assert(table_index != UINT32_MAX);

		if (compute)
			ID3D12GraphicsCommandList6_SetComputeRootDescriptorTable(d3d12_list, table_index, descriptor_set_ptr->sampler_handle);
		else
			ID3D12GraphicsCommandList6_SetGraphicsRootDescriptorTable(d3d12_list, table_index, descriptor_set_ptr->sampler_handle);
	}
}

static void directx12_cmdSetDynamicDescriptorSet(DirectX12_Device *device_ptr, DirectX12_CommandBuffer *command_buffer_ptr, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets, int compute)
{
	assert(device_ptr);
	assert(command_buffer_ptr);
	assert(descriptor_set);
	assert(num_dynamic_offsets == 0 || dynamic_offsets);

	DirectX12_PipelineLayout *pipeline_layout_ptr = (DirectX12_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)command_buffer_ptr->pipeline_layout);
	assert(pipeline_layout_ptr);

	DirectX12_DescriptorSet *descriptor_set_ptr = (DirectX12_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	DirectX12_DescriptorSetLayout *descriptor_set_layout_ptr = (DirectX12_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)descriptor_set_ptr->layout);
	assert(descriptor_set_layout_ptr);
	assert((descriptor_set_layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0);

	OPAL_UNUSED(num_dynamic_offsets);
	assert(num_dynamic_offsets == pipeline_layout_ptr->num_dynamic_descriptors);

	ID3D12GraphicsCommandList6 *d3d12_list = command_buffer_ptr->list;

	for (uint32_t i = 0; i < pipeline_layout_ptr->num_dynamic_descriptors; ++i)
	{
		const DirectX12_DescriptorInfo *info = &descriptor_set_layout_ptr->descriptors[i];
		const Opal_DescriptorSetEntry *entry = &descriptor_set_ptr->dynamic_entries[i];

		UINT parameter_index = pipeline_layout_ptr->dynamic_offset + i;

		Opal_Buffer buffer = (info->api_type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) ? entry->data.buffer_view.buffer : entry->data.storage_buffer_view.buffer;
		uint64_t offset = (info->api_type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) ? entry->data.buffer_view.offset : entry->data.storage_buffer_view.offset;

		DirectX12_Buffer *buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer);
		assert(buffer_ptr);

		D3D12_GPU_VIRTUAL_ADDRESS address = buffer_ptr->address + offset + dynamic_offsets[i];

		switch (info->api_type)
		{
			case D3D12_DESCRIPTOR_RANGE_TYPE_CBV:
			{
				if (compute)
					ID3D12GraphicsCommandList6_SetComputeRootConstantBufferView(d3d12_list, parameter_index, address);
				else
					ID3D12GraphicsCommandList6_SetGraphicsRootConstantBufferView(d3d12_list, parameter_index, address);
			}
			break;

			case D3D12_DESCRIPTOR_RANGE_TYPE_SRV:
			{
				if (compute)
					ID3D12GraphicsCommandList6_SetComputeRootShaderResourceView(d3d12_list, parameter_index, address);
				else
					ID3D12GraphicsCommandList6_SetGraphicsRootShaderResourceView(d3d12_list, parameter_index, address);
			}
			break;

			case D3D12_DESCRIPTOR_RANGE_TYPE_UAV:
			{
				if (compute)
					ID3D12GraphicsCommandList6_SetComputeRootUnorderedAccessView(d3d12_list, parameter_index, address);
				else
					ID3D12GraphicsCommandList6_SetGraphicsRootUnorderedAccessView(d3d12_list, parameter_index, address);
			}
			break;

			default: assert(0); break;
		}
	}
}

/*
 */
static Opal_Result directx12_createFramebufferDescriptorHeap(DirectX12_Device *device_ptr, DirectX12_FramebufferDescriptorHeap *heap_ptr)
{
	assert(device_ptr);
	assert(heap_ptr);

	ID3D12Device *d3d12_device = device_ptr->device;

	D3D12_DESCRIPTOR_HEAP_DESC heap_info = {0};
	heap_info.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	heap_info.NumDescriptors = 8;
	heap_info.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

	HRESULT hr = ID3D12Device_CreateDescriptorHeap(d3d12_device, &heap_info, &IID_ID3D12DescriptorHeap, &heap_ptr->rtv_heap);
	if (!SUCCEEDED(hr))
		return OPAL_DIRECTX12_ERROR;

	heap_info.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
	heap_info.NumDescriptors = 1;

	hr = ID3D12Device_CreateDescriptorHeap(d3d12_device, &heap_info, &IID_ID3D12DescriptorHeap, &heap_ptr->dsv_heap);
	if (!SUCCEEDED(hr))
		return OPAL_DIRECTX12_ERROR;

	return OPAL_SUCCESS;
}

static void directx12_destroyFramebufferDescriptorHeap(DirectX12_Device *device_ptr, DirectX12_FramebufferDescriptorHeap *heap_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(heap_ptr);

	ID3D12DescriptorHeap_Release(heap_ptr->rtv_heap);
	ID3D12DescriptorHeap_Release(heap_ptr->dsv_heap);
}

static void directx12_destroyQueue(DirectX12_Device *device_ptr, DirectX12_Queue *queue_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(queue_ptr);

	CloseHandle(queue_ptr->event);
	ID3D12Fence_Release(queue_ptr->fence);
	ID3D12CommandQueue_Release(queue_ptr->queue);
}

static void directx12_destroySemaphore(DirectX12_Device *device_ptr, DirectX12_Semaphore *semaphore_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(semaphore_ptr);

	CloseHandle(semaphore_ptr->event);
	ID3D12Fence_Release(semaphore_ptr->fence);
}

static void directx12_destroyFence(DirectX12_Device *device_ptr, DirectX12_Fence *fence_ptr)
{
	OPAL_UNUSED(device_ptr);
	OPAL_UNUSED(fence_ptr);

	// do nothing
}

static void directx12_destroyBuffer(DirectX12_Device *device_ptr, DirectX12_Buffer *buffer_ptr)
{
	assert(device_ptr);
	assert(buffer_ptr);

	ID3D12Resource_Release(buffer_ptr->buffer);
	directx12_allocatorFreeMemory(device_ptr, buffer_ptr->allocation);
}

static void directx12_destroyTexture(DirectX12_Device *device_ptr, DirectX12_Texture *texture_ptr)
{
	assert(device_ptr);
	assert(texture_ptr);

	ID3D12Resource_Release(texture_ptr->texture);
	directx12_allocatorFreeMemory(device_ptr, texture_ptr->allocation);
}

static void directx12_destroyTextureView(DirectX12_Device *device_ptr, DirectX12_TextureView *texture_view_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(texture_view_ptr);

	ID3D12Resource_Release(texture_view_ptr->texture);
}

static void directx12_destroySampler(DirectX12_Device *device_ptr, DirectX12_Sampler *sampler_ptr)
{
	OPAL_UNUSED(device_ptr);
	OPAL_UNUSED(sampler_ptr);

	// do nothing
}

static void directx12_destroyAccelerationStructure(DirectX12_Device *device_ptr, DirectX12_AccelerationStructure *acceleration_structure_ptr)
{
	assert(device_ptr);
	assert(acceleration_structure_ptr);

	ID3D12Resource_Release(acceleration_structure_ptr->buffer);
	directx12_allocatorFreeMemory(device_ptr, acceleration_structure_ptr->allocation);
}

static void directx12_destroyShaderBindingTable(DirectX12_Device *device_ptr, DirectX12_ShaderBindingTable *shader_binding_table_ptr)
{
	assert(device_ptr);
	assert(shader_binding_table_ptr);

	if (shader_binding_table_ptr->buffer != NULL)
	{
		ID3D12Resource_Unmap(shader_binding_table_ptr->buffer, 0, NULL);
		ID3D12Resource_Release(shader_binding_table_ptr->buffer);
		directx12_allocatorFreeMemory(device_ptr, shader_binding_table_ptr->allocation);
	}
}

static void directx12_destroyCommandAllocator(DirectX12_Device *device_ptr, DirectX12_CommandAllocator *command_allocator_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(command_allocator_ptr);

	ID3D12CommandAllocator_Release(command_allocator_ptr->allocator);
}

static void directx12_destroyCommandBuffer(DirectX12_Device *device_ptr, DirectX12_CommandBuffer *command_buffer_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(command_buffer_ptr);

	ID3D12GraphicsCommandList6_Release(command_buffer_ptr->list);
}

static void directx12_destroyShader(DirectX12_Device *device_ptr, DirectX12_Shader *shader_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(shader_ptr);

	free(shader_ptr->data);
}

static void directx12_destroyDescriptorHeap(DirectX12_Device *device_ptr, DirectX12_DescriptorHeap *descriptor_heap_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(descriptor_heap_ptr);

	if (descriptor_heap_ptr->resource_memory)
	{
		ID3D12DescriptorHeap_Release(descriptor_heap_ptr->resource_memory);
		opal_heapShutdown(&descriptor_heap_ptr->resource_heap);
	}

	if (descriptor_heap_ptr->sampler_memory)
	{
		ID3D12DescriptorHeap_Release(descriptor_heap_ptr->sampler_memory);
		opal_heapShutdown(&descriptor_heap_ptr->sampler_heap);
	}
}

static void directx12_destroyDescriptorSet(DirectX12_Device *device_ptr, DirectX12_DescriptorSet *descriptor_set_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(descriptor_set_ptr);

	free(descriptor_set_ptr->dynamic_entries);
	descriptor_set_ptr->dynamic_entries = NULL;

	if (descriptor_set_ptr->resource_handle.ptr == 0 && descriptor_set_ptr->sampler_handle.ptr == 0)
		return;

	DirectX12_DescriptorHeap *heap_ptr = (DirectX12_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)descriptor_set_ptr->heap);
	assert(heap_ptr);
	
	if (descriptor_set_ptr->resource_handle.ptr > 0)
	{
		Opal_Result opal_result = opal_heapFree(&heap_ptr->resource_heap, descriptor_set_ptr->resource_allocation);
		assert(opal_result == OPAL_SUCCESS);
	}

	if (descriptor_set_ptr->sampler_handle.ptr > 0)
	{
		Opal_Result opal_result = opal_heapFree(&heap_ptr->sampler_heap, descriptor_set_ptr->sampler_allocation);
		assert(opal_result == OPAL_SUCCESS);
	}
}

static void directx12_destroyDescriptorSetLayout(DirectX12_Device *device_ptr, DirectX12_DescriptorSetLayout *descriptor_set_layout_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(descriptor_set_layout_ptr);

	free(descriptor_set_layout_ptr->descriptors);
	descriptor_set_layout_ptr->descriptors = NULL;
}

static void directx12_destroyPipelineLayout(DirectX12_Device *device_ptr, DirectX12_PipelineLayout *pipeline_layout_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(pipeline_layout_ptr);

	if (pipeline_layout_ptr->num_layout_table_offsets > 0)
	{
		free(pipeline_layout_ptr->layout_table_offsets);
		pipeline_layout_ptr->layout_table_offsets = NULL;
	}

	ID3D12RootSignature_Release(pipeline_layout_ptr->root_signature);
}

static void directx12_destroyGraphicsPipeline(DirectX12_Device *device_ptr, DirectX12_GraphicsPipeline *pipeline_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(pipeline_ptr);

	if (pipeline_ptr->pipeline_state)
		ID3D12PipelineState_Release(pipeline_ptr->pipeline_state);
}

static void directx12_destroyComputePipeline(DirectX12_Device *device_ptr, DirectX12_ComputePipeline *pipeline_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(pipeline_ptr);

	if (pipeline_ptr->pipeline_state)
		ID3D12PipelineState_Release(pipeline_ptr->pipeline_state);
}

static void directx12_destroyRaytracePipeline(DirectX12_Device *device_ptr, DirectX12_RaytracePipeline *pipeline_ptr)
{
	OPAL_UNUSED(device_ptr);
	assert(pipeline_ptr);

	if (pipeline_ptr->state_object)
		ID3D12StateObject_Release(pipeline_ptr->state_object);

	if (pipeline_ptr->shader_handles)
		free(pipeline_ptr->shader_handles);
}

static void directx12_destroySwapchain(DirectX12_Device *device_ptr, DirectX12_Swapchain *swapchain_ptr)
{
	assert(device_ptr);
	assert(swapchain_ptr);

	for (uint32_t i = 0; i < swapchain_ptr->num_textures; ++i)
	{
		DirectX12_TextureView *texture_view_ptr = (DirectX12_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)swapchain_ptr->texture_views[i]);
		assert(texture_view_ptr);

		DirectX12_Texture *texture_ptr = (DirectX12_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)swapchain_ptr->textures[i]);
		assert(texture_ptr);

		directx12_destroyTextureView(device_ptr, texture_view_ptr);
		ID3D12Resource_Release(texture_ptr->texture);

		opal_poolRemoveElement(&device_ptr->texture_views, (Opal_PoolHandle)swapchain_ptr->texture_views[i]);
		opal_poolRemoveElement(&device_ptr->textures, (Opal_PoolHandle)swapchain_ptr->textures[i]);
	}

	free(swapchain_ptr->textures);
	free(swapchain_ptr->texture_views);

	if (swapchain_ptr->swapchain)
		IDXGISwapChain3_Release(swapchain_ptr->swapchain);
}

/*
 */
static Opal_Result directx12_deviceGetInfo(Opal_Device this, Opal_DeviceInfo *info)
{
	assert(this);
	assert(info);

	DirectX12_Device *ptr = (DirectX12_Device *)this;
	return directx12_helperFillDeviceInfo(ptr->adapter, ptr->device, info);
}

static Opal_Result directx12_deviceGetQueue(Opal_Device this, Opal_DeviceEngineType engine_type, uint32_t index, Opal_Queue *queue)
{
	assert(this);
	assert(queue);
	assert(engine_type < OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX);

	DirectX12_Device *ptr = (DirectX12_Device *)this;
	uint32_t queue_count = ptr->device_engines_info.queue_counts[engine_type];

	if (index >= queue_count)
		return OPAL_INVALID_QUEUE_INDEX;

	Opal_Queue *queue_handles = ptr->queue_handles[engine_type];
	assert(queue_handles);

	*queue = queue_handles[index];
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceGetAccelerationStructurePrebuildInfo(Opal_Device this, const Opal_AccelerationStructureBuildDesc *desc, Opal_AccelerationStructurePrebuildInfo *info)
{
	assert(this);
	assert(desc);
	assert(info);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Device *d3d12_device = device_ptr->device;

	ID3D12Device5 *d3d12_device5 = NULL;
	HRESULT hr = ID3D12Device_QueryInterface(d3d12_device, &IID_ID3D12Device5, &d3d12_device5);
	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {0};
	inputs.Type = directx12_helperToAccelerationStructureType(desc->type);
	inputs.Flags = directx12_helperToAccelerationStructureBuildFlags(desc->build_flags);
	inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

	if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL)
	{
		uint32_t num_geometries = desc->input.bottom_level.num_geometries;

		opal_bumpReset(&device_ptr->bump);
		uint32_t geometries_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(D3D12_RAYTRACING_GEOMETRY_DESC) * num_geometries);

		D3D12_RAYTRACING_GEOMETRY_DESC *geometries = (D3D12_RAYTRACING_GEOMETRY_DESC *)(device_ptr->bump.data + geometries_offset);
		memset(geometries, 0, sizeof(D3D12_RAYTRACING_GEOMETRY_DESC) * num_geometries);

		inputs.NumDescs = desc->input.bottom_level.num_geometries;
		inputs.pGeometryDescs = geometries;

		for (uint32_t i = 0; i < num_geometries; ++i)
		{
			const Opal_AccelerationStructureGeometry *opal_geometry = &desc->input.bottom_level.geometries[i];
			D3D12_RAYTRACING_GEOMETRY_DESC *geometry = &geometries[i];

			geometry->Type = directx12_helperToAccelerationStructureGeometryType(opal_geometry->type);
			geometry->Flags = directx12_helperToAccelerationStructureGeometryFlags(opal_geometry->flags);

			if (opal_geometry->type == OPAL_ACCELERATION_STRUCTURE_GEOMETRY_TYPE_TRIANGLES)
			{
				const Opal_AccelerationStructureGeometryDataTriangles *opal_triangles = &opal_geometry->data.triangles;
				D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC *triangles = &geometry->Triangles;

				triangles->IndexFormat = directx12_helperToDXGIIndexFormat(opal_triangles->index_format);
				triangles->VertexFormat = directx12_helperToDXGIVertexFormat(opal_triangles->vertex_format);
				triangles->IndexCount = opal_triangles->num_indices;
				triangles->VertexCount = opal_triangles->num_vertices;
				triangles->VertexBuffer.StrideInBytes = opal_triangles->vertex_stride;
			}
			else if (opal_geometry->type == OPAL_ACCELERATION_STRUCTURE_GEOMETRY_TYPE_AABBS)
			{
				const Opal_AccelerationStructureGeometryDataAABBs *opal_aabbs = &opal_geometry->data.aabbs;
				D3D12_RAYTRACING_GEOMETRY_AABBS_DESC *aabbs = &geometry->AABBs;

				aabbs->AABBCount = opal_aabbs->num_entries;
				aabbs->AABBs.StrideInBytes = opal_aabbs->stride;
			}
			else
				assert(0);
		}
	}
	else if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL)
	{
		inputs.NumDescs = desc->input.top_level.num_instances;
	}
	else
		assert(0);

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO build_info = {0};
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(d3d12_device5, &inputs, &build_info);
	ID3D12Device5_Release(d3d12_device5);

	info->acceleration_structure_size = build_info.ResultDataMaxSizeInBytes;
	info->build_scratch_size = build_info.ScratchDataSizeInBytes;
	info->update_scratch_size = build_info.UpdateScratchDataSizeInBytes;

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceGetBufferTextureLayout(Opal_Device this, Opal_TextureFormat format, uint32_t plane, Opal_Extent3D size, uint32_t layer_count, Opal_BufferTextureLayout *layout)
{
	assert(this);
	assert(layout);
	assert(size.width > 0);
	assert(size.height > 0);
	assert(size.depth > 0);
	assert(layer_count > 0);
	assert(size.depth == 1 || layer_count == 1);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DXGI_FORMAT dxgi_format = directx12_helperToDXGITextureFormat(format);
	if (dxgi_format == DXGI_FORMAT_UNKNOWN)
		return OPAL_TEXTURE_FORMAT_NOT_SUPPORTED;

	Opal_FormatBlock block = opal_formatGetBlock(opal_formatToPlaneCopyFormat(format, plane));
	assert(block.size > 0);

	D3D12_RESOURCE_DESC texture_info = {0};
	texture_info.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	texture_info.Width = alignUp(size.width, block.width);
	texture_info.Height = alignUp(size.height, block.height);
	texture_info.DepthOrArraySize = 1;
	texture_info.MipLevels = 1;
	texture_info.Format = dxgi_format;
	texture_info.SampleDesc.Count = 1;
	texture_info.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {0};
	UINT num_rows = 0;
	UINT64 total_size = 0;

	ID3D12Device_GetCopyableFootprints(device_ptr->device, &texture_info, plane, 1, 0, &footprint, &num_rows, NULL, &total_size);
	if (total_size == UINT64_MAX)
		return directx12_checkResult(device_ptr, E_FAIL);

	uint64_t slice_size = (uint64_t)footprint.Footprint.RowPitch * num_rows;
	if (layer_count > 1)
		slice_size = alignUpul(slice_size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);

	layout->offset_alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
	layout->size = slice_size * size.depth * layer_count;
	layout->slice_size = slice_size;
	layout->row_size = footprint.Footprint.RowPitch;
	layout->num_rows = num_rows;

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceGetSupportedSurfaceFormats(Opal_Device this, Opal_Surface surface, uint32_t *num_formats, Opal_SurfaceFormat *formats)
{
	assert(this);
	assert(surface);
	assert(num_formats);

	static Opal_SurfaceFormat allowed_formats[] =
	{
		OPAL_TEXTURE_FORMAT_BGRA8_UNORM, OPAL_COLOR_SPACE_SRGB,
		OPAL_TEXTURE_FORMAT_BGRA8_UNORM_SRGB, OPAL_COLOR_SPACE_SRGB,
		OPAL_TEXTURE_FORMAT_RGBA8_UNORM, OPAL_COLOR_SPACE_SRGB,
		OPAL_TEXTURE_FORMAT_RGBA8_UNORM_SRGB, OPAL_COLOR_SPACE_SRGB,
		// TODO: add rgb10a2 + hdr10 support
	};
	static uint32_t num_allowed_formats = sizeof(allowed_formats) / sizeof(Opal_SurfaceFormat);

	*num_formats = num_allowed_formats;

	if (formats)
		memcpy(formats, &allowed_formats, sizeof(Opal_SurfaceFormat) * num_allowed_formats);

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceGetSupportedPresentModes(Opal_Device this, Opal_Surface surface, uint32_t *num_present_modes, Opal_PresentMode *present_modes)
{
	assert(this);
	assert(surface);
	assert(num_present_modes);

	static Opal_PresentMode allowed_present_modes[] =
	{
		OPAL_PRESENT_MODE_FIFO,
		OPAL_PRESENT_MODE_IMMEDIATE,
		OPAL_PRESENT_MODE_MAILBOX,
	};
	static uint32_t num_allowed_present_modes = sizeof(allowed_present_modes) / sizeof(Opal_PresentMode);

	*num_present_modes = num_allowed_present_modes;

	if (present_modes)
		memcpy(present_modes, &allowed_present_modes, sizeof(Opal_PresentMode) * num_allowed_present_modes);

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceGetPreferredSurfaceFormat(Opal_Device this, Opal_Surface surface, Opal_SurfaceFormat *format)
{
	assert(this);
	assert(surface);
	assert(format);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	uint32_t num_formats = 0;
	directx12_deviceGetSupportedSurfaceFormats(this, surface, &num_formats, NULL);

	if (num_formats == 0)
		return OPAL_SURFACE_NOT_DRAWABLE;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(Opal_SurfaceFormat) * num_formats);
	Opal_SurfaceFormat *formats = (Opal_SurfaceFormat *)(device_ptr->bump.data);

	directx12_deviceGetSupportedSurfaceFormats(this, surface, &num_formats, formats);

	Opal_TextureFormat optimal_format = OPAL_TEXTURE_FORMAT_BGRA8_UNORM;
	Opal_ColorSpace optimal_color_space = OPAL_COLOR_SPACE_SRGB;

	*format = formats[0];
	for (uint32_t i = 0; i < num_formats; ++i)
	{
		if (formats[i].texture_format == optimal_format && formats[i].color_space == optimal_color_space)
		{
			format->texture_format = optimal_format;
			format->color_space = optimal_color_space;
			break;
		}
	}

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceGetPreferredSurfacePresentMode(Opal_Device this, Opal_Surface surface, Opal_PresentMode *present_mode)
{
	assert(this);
	assert(surface);
	assert(present_mode);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	uint32_t num_present_modes = 0;
	directx12_deviceGetSupportedPresentModes(this, surface, &num_present_modes, NULL);

	if (num_present_modes == 0)
		return OPAL_SURFACE_NOT_PRESENTABLE;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(Opal_PresentMode) * num_present_modes);
	Opal_PresentMode *present_modes = (Opal_PresentMode *)(device_ptr->bump.data);

	directx12_deviceGetSupportedPresentModes(this, surface, &num_present_modes, present_modes);

	// TODO: it's probably a good idea to search for mailbox for high performance device,
	//       but for low power device fifo will drain less battery by adding latency
	Opal_PresentMode optimal_present_mode = OPAL_PRESENT_MODE_MAILBOX;

	*present_mode = present_modes[0];
	for (uint32_t i = 0; i < num_present_modes; ++i)
	{
		if (present_modes[i] == optimal_present_mode)
		{
			*present_mode = optimal_present_mode;
			break;
		}
	}

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateSemaphore(Opal_Device this, const Opal_SemaphoreDesc *desc, Opal_Semaphore *semaphore)
{
	assert(this);
	assert(desc);
	assert(semaphore);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Device *d3d12_device = device_ptr->device;

	ID3D12Fence *d3d12_fence = NULL;

	D3D12_FENCE_FLAGS flags = D3D12_FENCE_FLAG_NONE;
	HRESULT hr = ID3D12Device_CreateFence(d3d12_device, desc->initial_value, flags, &IID_ID3D12Fence, &d3d12_fence);
	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	DirectX12_Semaphore result = {0};
	result.fence = d3d12_fence;
	result.event = CreateEventEx(NULL, FALSE, FALSE, EVENT_ALL_ACCESS);

	*semaphore = (Opal_Semaphore)opal_poolAddElement(&device_ptr->semaphores, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateFence(Opal_Device this, Opal_Fence *fence)
{
	assert(this);
	assert(fence);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_Fence result = {0};

	*fence = (Opal_Fence)opal_poolAddElement(&device_ptr->fences, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateBuffer(Opal_Device this, const Opal_BufferDesc *desc, Opal_Buffer *buffer)
{
	assert(this);
	assert(desc);
	assert(buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Resource *d3d12_buffer = NULL;
	DirectX12_Allocation allocation = {0};

	// fill buffer info
	D3D12_RESOURCE_DESC buffer_info = {0};
	buffer_info.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	buffer_info.Alignment = 0;
	buffer_info.Width = desc->size;
	buffer_info.Height = 1;
	buffer_info.DepthOrArraySize = 1;
	buffer_info.MipLevels = 1;
	buffer_info.Format = DXGI_FORMAT_UNKNOWN;
	buffer_info.SampleDesc.Count = 1;
	buffer_info.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	buffer_info.Flags = directx12_helperToBufferFlags(desc->memory_type, desc->usage);

	D3D12_RESOURCE_STATES initial_state = directx12_helperToBufferState(desc->memory_type, desc->usage, desc->initial_state);
	Opal_Result opal_result = directx12_createBuffer(device_ptr, &buffer_info, initial_state, desc->memory_type, desc->hint, &d3d12_buffer, &allocation);
	if (opal_result != OPAL_SUCCESS)
		return opal_result;

	// create opal struct
	DirectX12_Buffer result = {0};
	result.buffer = d3d12_buffer;
	result.address = ID3D12Resource_GetGPUVirtualAddress(d3d12_buffer);
	result.allocation = allocation;
	result.usage = desc->usage;
	result.memory_type = desc->memory_type;

	*buffer = (Opal_Buffer)opal_poolAddElement(&device_ptr->buffers, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateTexture(Opal_Device this, const Opal_TextureDesc *desc, Opal_Texture *texture)
{
	assert(this);
	assert(desc);
	assert(texture);
	assert(desc->type != OPAL_TEXTURE_TYPE_3D || desc->layer_count == 1);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Device *d3d12_device = device_ptr->device;

	ID3D12Resource *d3d12_texture = NULL;
	DirectX12_Allocation allocation = {0};

	DXGI_FORMAT typed_format = directx12_helperToDXGITextureFormat(desc->format);

	// fill texture info
	D3D12_RESOURCE_DESC texture_info = {0};
	texture_info.Dimension = directx12_helperToTextureDimension(desc->type);
	texture_info.Alignment = 0;
	texture_info.Width = desc->width;
	texture_info.Height = desc->height;
	texture_info.DepthOrArraySize = (UINT16)((desc->type != OPAL_TEXTURE_TYPE_3D) ? desc->layer_count : desc->depth);
	texture_info.MipLevels = (UINT16)desc->mip_count;
	texture_info.Format = typed_format;
	texture_info.SampleDesc.Count = directx12_helperToSampleCount(desc->samples);
	texture_info.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	texture_info.Flags = directx12_helperToTextureFlags(desc->format, desc->usage);

	if (desc->usage & (OPAL_TEXTURE_USAGE_FRAGMENT_SHADER_SAMPLED | OPAL_TEXTURE_USAGE_NON_FRAGMENT_SHADER_SAMPLED))
		texture_info.Format = directx12_helperToDepthTypelessFormat(texture_info.Format);

	D3D12_RESOURCE_ALLOCATION_INFO allocation_info = {0};
	ID3D12Device_GetResourceAllocationInfo(d3d12_device, &allocation_info, 0, 1, &texture_info);

	// fill allocation info
	DirectX12_AllocationDesc allocation_desc = {0};
	allocation_desc.size = allocation_info.SizeInBytes;
	allocation_desc.alignment = allocation_info.Alignment;
	allocation_desc.resource_type = directx12_helperToTextureResourceType(desc->usage, desc->samples);
	allocation_desc.allocation_type = OPAL_ALLOCATION_MEMORY_TYPE_DEVICE_LOCAL;
	allocation_desc.hint = desc->hint;

	Opal_Result opal_result = directx12_deviceAllocateMemory(device_ptr, &allocation_desc, &allocation);
	if (opal_result != OPAL_SUCCESS)
		return opal_result;

	assert(allocation.offset % allocation_info.Alignment == 0);

	D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_COMMON;
	HRESULT hr = ID3D12Device_CreatePlacedResource(d3d12_device, allocation.memory, allocation.offset, &texture_info, initial_state, NULL, &IID_ID3D12Resource, &d3d12_texture);
	if (!SUCCEEDED(hr))
	{
		directx12_allocatorFreeMemory(device_ptr, allocation);
		return directx12_checkResult(device_ptr, hr);
	}

	// create opal struct
	DirectX12_Texture result = {0};
	result.texture = d3d12_texture;
	result.format = typed_format;
	result.dimension = texture_info.Dimension;
	result.mip_count = texture_info.MipLevels;
	result.layer_count = desc->layer_count;
	result.plane_count = opal_formatGetPlaneCount(desc->format);
	result.samples = texture_info.SampleDesc.Count;
	result.allocation = allocation;
	result.usage = desc->usage;
	result.opal_format = desc->format;
	result.swapchain_texture = FALSE;

	*texture = (Opal_Texture)opal_poolAddElement(&device_ptr->textures, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateTextureView(Opal_Device this, const Opal_TextureViewDesc *desc, Opal_TextureView *texture_view)
{
	assert(this);
	assert(desc);
	assert(texture_view);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_Texture *texture_ptr = (DirectX12_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)desc->texture);
	assert(texture_ptr);
	assert(texture_ptr->swapchain_texture == FALSE);
	assert(desc->plane_count > 0);
	assert(desc->base_plane + desc->plane_count <= texture_ptr->plane_count);

	DXGI_FORMAT format = texture_ptr->format;
	UINT samples = texture_ptr->samples;
	UINT plane = desc->base_plane;

	D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {0};
	srv_desc.Format = directx12_helperToShaderResourceFormat(format, plane);
	srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {0};
	uav_desc.Format = format;

	D3D12_RENDER_TARGET_VIEW_DESC rtv_desc = {0};
	rtv_desc.Format = format;

	D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = {0};
	dsv_desc.Format = format;
	dsv_desc.Flags = D3D12_DSV_FLAG_NONE;

	switch (desc->type)
	{
		case OPAL_TEXTURE_VIEW_TYPE_1D:
		{
			if (desc->base_layer == 0)
			{
				srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
				srv_desc.Texture1D.MostDetailedMip = desc->base_mip;
				srv_desc.Texture1D.MipLevels = desc->mip_count;
				srv_desc.Texture1D.ResourceMinLODClamp = 0.0f;

				uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
				uav_desc.Texture1D.MipSlice = desc->base_mip;
			}

			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
			rtv_desc.Texture1DArray.MipSlice = desc->base_mip;
			rtv_desc.Texture1DArray.FirstArraySlice = desc->base_layer;
			rtv_desc.Texture1DArray.ArraySize = 1;

			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
			dsv_desc.Texture1DArray.MipSlice = desc->base_mip;
			dsv_desc.Texture1DArray.FirstArraySlice = desc->base_layer;
			dsv_desc.Texture1DArray.ArraySize = 1;
		}
		break;

		case OPAL_TEXTURE_VIEW_TYPE_2D:
		{
			if (samples == 1)
			{
				if (desc->base_layer == 0)
				{
					srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
					srv_desc.Texture2D.MostDetailedMip = desc->base_mip;
					srv_desc.Texture2D.MipLevels = desc->mip_count;
					srv_desc.Texture2D.PlaneSlice = plane;
					srv_desc.Texture2D.ResourceMinLODClamp = 0.0f;

					uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
					uav_desc.Texture2D.MipSlice = desc->base_mip;
					uav_desc.Texture2D.PlaneSlice = 0;
				}

				rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
				rtv_desc.Texture2DArray.MipSlice = desc->base_mip;
				rtv_desc.Texture2DArray.FirstArraySlice = desc->base_layer;
				rtv_desc.Texture2DArray.ArraySize = 1;
				rtv_desc.Texture2DArray.PlaneSlice = 0;

				dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
				dsv_desc.Texture2DArray.MipSlice = desc->base_mip;
				dsv_desc.Texture2DArray.FirstArraySlice = desc->base_layer;
				dsv_desc.Texture2DArray.ArraySize = 1;
			}
			else
			{
				if (desc->base_layer == 0)
					srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;

				rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
				rtv_desc.Texture2DMSArray.FirstArraySlice = desc->base_layer;
				rtv_desc.Texture2DMSArray.ArraySize = 1;

				dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
				dsv_desc.Texture2DMSArray.FirstArraySlice = desc->base_layer;
				dsv_desc.Texture2DMSArray.ArraySize = 1;
			}
		}
		break;

		case OPAL_TEXTURE_VIEW_TYPE_2D_ARRAY:
		{
			if (samples == 1)
			{
				srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
				srv_desc.Texture2DArray.MostDetailedMip = desc->base_mip;
				srv_desc.Texture2DArray.MipLevels = desc->mip_count;
				srv_desc.Texture2DArray.FirstArraySlice = desc->base_layer;
				srv_desc.Texture2DArray.ArraySize = desc->layer_count;
				srv_desc.Texture2DArray.PlaneSlice = plane;
				srv_desc.Texture2DArray.ResourceMinLODClamp = 0.0f;

				uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
				uav_desc.Texture2DArray.MipSlice = desc->base_mip;
				uav_desc.Texture2DArray.FirstArraySlice = desc->base_layer;
				uav_desc.Texture2DArray.ArraySize = desc->layer_count;
				uav_desc.Texture2DArray.PlaneSlice = 0;

				rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
				rtv_desc.Texture2DArray.MipSlice = desc->base_mip;
				rtv_desc.Texture2DArray.FirstArraySlice = desc->base_layer;
				rtv_desc.Texture2DArray.ArraySize = desc->layer_count;
				rtv_desc.Texture2DArray.PlaneSlice = 0;

				dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
				dsv_desc.Texture2DArray.MipSlice = desc->base_mip;
				dsv_desc.Texture2DArray.FirstArraySlice = desc->base_layer;
				dsv_desc.Texture2DArray.ArraySize = desc->layer_count;
			}
			else
			{
				srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
				srv_desc.Texture2DMSArray.FirstArraySlice = desc->base_layer;
				srv_desc.Texture2DMSArray.ArraySize = desc->layer_count;

				rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
				rtv_desc.Texture2DMSArray.FirstArraySlice = desc->base_layer;
				rtv_desc.Texture2DMSArray.ArraySize = desc->layer_count;

				dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
				dsv_desc.Texture2DMSArray.FirstArraySlice = desc->base_layer;
				dsv_desc.Texture2DMSArray.ArraySize = desc->layer_count;
			}
		}
		break;

		case OPAL_TEXTURE_VIEW_TYPE_CUBE:
		{
			if (desc->base_layer == 0)
			{
				srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
				srv_desc.TextureCube.MostDetailedMip = desc->base_mip;
				srv_desc.TextureCube.MipLevels = desc->mip_count;
				srv_desc.TextureCube.ResourceMinLODClamp = 0.0f;
			}
		}
		break;

		case OPAL_TEXTURE_VIEW_TYPE_CUBE_ARRAY:
		{
			srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
			srv_desc.TextureCubeArray.MostDetailedMip = desc->base_mip;
			srv_desc.TextureCubeArray.MipLevels = desc->mip_count;
			srv_desc.TextureCubeArray.First2DArrayFace = desc->base_layer;
			srv_desc.TextureCubeArray.NumCubes = desc->layer_count;
			srv_desc.TextureCubeArray.ResourceMinLODClamp = 0.0f;
		}
		break;

		case OPAL_TEXTURE_VIEW_TYPE_3D:
		{
			srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
			srv_desc.Texture3D.MostDetailedMip = desc->base_mip;
			srv_desc.Texture3D.MipLevels = desc->mip_count;
			srv_desc.Texture3D.ResourceMinLODClamp = 0.0f;

			uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
			uav_desc.Texture3D.MipSlice = desc->base_mip;
			uav_desc.Texture3D.FirstWSlice = 0;
			uav_desc.Texture3D.WSize = (UINT)-1;

			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
			rtv_desc.Texture3D.MipSlice = desc->base_mip;
			rtv_desc.Texture3D.FirstWSlice = 0;
			rtv_desc.Texture3D.WSize = 1;
		}
		break;
	}

	ID3D12Resource_AddRef(texture_ptr->texture);

	// create opal struct
	DirectX12_TextureView result = {0};
	result.texture = texture_ptr->texture;
	memcpy(&result.srv_desc, &srv_desc, sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC));
	memcpy(&result.uav_desc, &uav_desc, sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC));
	memcpy(&result.rtv_desc, &rtv_desc, sizeof(D3D12_RENDER_TARGET_VIEW_DESC));
	memcpy(&result.dsv_desc, &dsv_desc, sizeof(D3D12_DEPTH_STENCIL_VIEW_DESC));
	result.layer_count = desc->layer_count;
	result.plane_count = desc->plane_count;
	result.opal_format = texture_ptr->opal_format;
	result.swapchain_texture = FALSE;

	*texture_view = (Opal_TextureView)opal_poolAddElement(&device_ptr->texture_views, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateSampler(Opal_Device this, const Opal_SamplerDesc *desc, Opal_Sampler *sampler)
{
	assert(this);
	assert(desc);
	assert(sampler);
	assert(desc->max_anisotropy >= 1 && desc->max_anisotropy <= 16);
	assert(desc->max_anisotropy == 1 || (desc->min_filter == OPAL_SAMPLER_FILTER_MODE_LINEAR && desc->mag_filter == OPAL_SAMPLER_FILTER_MODE_LINEAR && desc->mip_filter == OPAL_SAMPLER_FILTER_MODE_LINEAR));

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	// create opal struct
	DirectX12_Sampler result = {0};
	result.desc.Filter = directx12_helperToSamplerFilter(desc->min_filter, desc->mag_filter, desc->mip_filter, desc->max_anisotropy, desc->compare_enable);
	result.desc.AddressU = directx12_helperToSamplerAddressMode(desc->address_mode_u);
	result.desc.AddressV = directx12_helperToSamplerAddressMode(desc->address_mode_v);
	result.desc.AddressW = directx12_helperToSamplerAddressMode(desc->address_mode_w);
	result.desc.MaxAnisotropy = desc->max_anisotropy;
	result.desc.MinLOD = desc->min_lod;
	result.desc.MaxLOD = desc->max_lod;

	if (desc->compare_enable)
		result.desc.ComparisonFunc = directx12_helperToComparisonFunc(desc->compare_op);

	*sampler = (Opal_Sampler)opal_poolAddElement(&device_ptr->samplers, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateAccelerationStructure(Opal_Device this, const Opal_AccelerationStructureDesc *desc, Opal_AccelerationStructure *acceleration_structure)
{
	assert(this);
	assert(desc);
	assert(acceleration_structure);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Resource *d3d12_buffer = NULL;
	DirectX12_Allocation allocation = {0};

	// fill buffer info
	D3D12_RESOURCE_DESC buffer_info = {0};
	buffer_info.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	buffer_info.Alignment = 0;
	buffer_info.Width = desc->size;
	buffer_info.Height = 1;
	buffer_info.DepthOrArraySize = 1;
	buffer_info.MipLevels = 1;
	buffer_info.Format = DXGI_FORMAT_UNKNOWN;
	buffer_info.SampleDesc.Count = 1;
	buffer_info.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	buffer_info.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

	D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
	Opal_Result opal_result = directx12_createBuffer(device_ptr, &buffer_info, initial_state, OPAL_ALLOCATION_MEMORY_TYPE_DEVICE_LOCAL, OPAL_ALLOCATION_HINT_AUTO, &d3d12_buffer, &allocation);
	if (opal_result != OPAL_SUCCESS)
		return opal_result;

	DirectX12_AccelerationStructure result = {0};
	result.buffer = d3d12_buffer;
	result.address = ID3D12Resource_GetGPUVirtualAddress(d3d12_buffer);
	result.allocation = allocation;
	result.type = directx12_helperToAccelerationStructureType(desc->type);

	*acceleration_structure = (Opal_AccelerationStructure)opal_poolAddElement(&device_ptr->acceleration_structures, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateShaderBindingTable(Opal_Device this, Opal_RaytracePipeline pipeline, Opal_ShaderBindingTable *shader_binding_table)
{
	assert(this);
	assert(pipeline);
	assert(shader_binding_table);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_ShaderBindingTable result = {0};
	result.pipeline = pipeline;

	*shader_binding_table = (Opal_Sampler)opal_poolAddElement(&device_ptr->shader_binding_tables, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateCommandAllocator(Opal_Device this, Opal_Queue queue, Opal_CommandAllocator *command_allocator)
{
	assert(this);
	assert(queue);
	assert(command_allocator);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Device *d3d12_device = device_ptr->device;

	DirectX12_Queue *queue_ptr = (DirectX12_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)queue);
	assert(queue_ptr);

	DirectX12_CommandAllocator result = {0};
	result.type = queue_ptr->type;

	HRESULT hr = ID3D12Device_CreateCommandAllocator(d3d12_device, queue_ptr->type, &IID_ID3D12CommandAllocator, &result.allocator);
	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	*command_allocator = (Opal_CommandAllocator)opal_poolAddElement(&device_ptr->command_allocators, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateCommandBuffer(Opal_Device this, Opal_CommandAllocator command_allocator, Opal_CommandBuffer *command_buffer)
{
	assert(this);
	assert(command_allocator);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Device *d3d12_device = device_ptr->device;

	DirectX12_CommandAllocator *command_allocator_ptr = (DirectX12_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, (Opal_PoolHandle)command_allocator);
	assert(command_allocator_ptr);
	assert(command_allocator_ptr->allocator);

	ID3D12CommandAllocator *d3d12_command_allocator = command_allocator_ptr->allocator;

	ID3D12GraphicsCommandList6 *d3d12_command_list = NULL;
	HRESULT hr = ID3D12Device_CreateCommandList(d3d12_device, 0, command_allocator_ptr->type, d3d12_command_allocator, NULL, &IID_ID3D12GraphicsCommandList6, &d3d12_command_list);
	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	hr = ID3D12GraphicsCommandList6_Close(d3d12_command_list);
	if (!SUCCEEDED(hr))
	{
		ID3D12GraphicsCommandList6_Release(d3d12_command_list);
		return directx12_checkResult(device_ptr, hr);
	}

	DirectX12_CommandBuffer result = {0};
	result.list = d3d12_command_list;
	result.allocator = command_allocator;
	result.recording = 0;

	// TODO: add handle to DirectX12_CommandAllocator instance

	*command_buffer = (Opal_CommandBuffer)opal_poolAddElement(&device_ptr->command_buffers, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateShader(Opal_Device this, const Opal_ShaderDesc *desc, Opal_Shader *shader)
{
	assert(this);
	assert(desc);
	assert(shader);
	assert(desc->type == OPAL_SHADER_SOURCE_TYPE_DXIL_BINARY);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_Shader result = {0};
	result.data = malloc(desc->size);
	result.size = desc->size;

	memcpy(result.data, desc->data, desc->size);

	*shader = (Opal_CommandAllocator)opal_poolAddElement(&device_ptr->shaders, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateDescriptorHeap(Opal_Device this, const Opal_DescriptorHeapDesc *desc, Opal_DescriptorHeap *descriptor_heap)
{
	assert(this);
	assert(desc);
	assert(descriptor_heap);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Device *d3d12_device = device_ptr->device;

	DirectX12_DescriptorHeap result = {0};

	if (desc->num_resource_descriptors > 0)
	{
		D3D12_DESCRIPTOR_HEAP_DESC heap_info = {0};
		heap_info.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heap_info.NumDescriptors = desc->num_resource_descriptors;
		heap_info.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

		HRESULT hr = ID3D12Device_CreateDescriptorHeap(d3d12_device, &heap_info, &IID_ID3D12DescriptorHeap, &result.resource_memory);
		if (!SUCCEEDED(hr))
			return directx12_checkResult(device_ptr, hr);

		Opal_Result opal_result = opal_heapInitialize(&result.resource_heap, desc->num_resource_descriptors, desc->num_resource_descriptors);
		OPAL_UNUSED(opal_result);
	}

	if (desc->num_sampler_descriptors > 0)
	{
		D3D12_DESCRIPTOR_HEAP_DESC heap_info = {0};
		heap_info.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
		heap_info.NumDescriptors = desc->num_sampler_descriptors;
		heap_info.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

		HRESULT hr = ID3D12Device_CreateDescriptorHeap(d3d12_device, &heap_info, &IID_ID3D12DescriptorHeap, &result.sampler_memory);
		if (!SUCCEEDED(hr))
		{
			directx12_destroyDescriptorHeap(device_ptr, &result);
			return directx12_checkResult(device_ptr, hr);
		}

		Opal_Result opal_result = opal_heapInitialize(&result.sampler_heap, desc->num_sampler_descriptors, desc->num_sampler_descriptors);
		OPAL_UNUSED(opal_result);
	}

	*descriptor_heap = (Opal_DescriptorHeap)opal_poolAddElement(&device_ptr->descriptor_heaps, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateDescriptorSetLayout(Opal_Device this, const Opal_DescriptorSetLayoutDesc *desc, Opal_DescriptorSetLayout *descriptor_set_layout)
{
	assert(this);
	assert(desc);
	assert(desc->num_entries > 0);
	assert(desc->entries);
	assert(descriptor_set_layout);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_DescriptorSetLayout result = {0};
	result.flags = desc->flags;

	uint32_t num_entries = desc->num_entries;
	const Opal_DescriptorSetLayoutEntry *entries = desc->entries;

	uint32_t dynamic = (desc->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0;

	if (dynamic)
	{
		if (num_entries > device_ptr->max_dynamic_buffers)
			return OPAL_NOT_SUPPORTED;

		for (uint32_t i = 0; i < num_entries; ++i)
		{
			Opal_DescriptorType type = entries[i].type;
			if (type != OPAL_DESCRIPTOR_TYPE_UNIFORM_BUFFER && type != OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER && type != OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER_READONLY)
				return OPAL_NOT_SUPPORTED;
		}
	}

	for (uint32_t i = 0; i < num_entries; ++i)
	{
		switch (entries[i].type)
		{
			case OPAL_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
			{
				result.num_cbv_descriptors++;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER_READONLY:
			case OPAL_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE:
			{
				result.num_srv_descriptors++;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_1D:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_2D:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_2D_ARRAY:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_CUBE:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_CUBE_ARRAY:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_3D:
			case OPAL_DESCRIPTOR_TYPE_MULTISAMPLED_TEXTURE_2D:
			{
				assert(entries[i].texture_format != OPAL_TEXTURE_FORMAT_UNDEFINED);
				result.num_srv_descriptors++;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER:
			{
				result.num_uav_descriptors++;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_1D:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_2D:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_2D_ARRAY:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_3D:
			{
				assert(entries[i].texture_format != OPAL_TEXTURE_FORMAT_UNDEFINED);
				result.num_uav_descriptors++;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_SAMPLER:
			case OPAL_DESCRIPTOR_TYPE_COMPARE_SAMPLER:
			{
				result.num_sampler_descriptors++;
			}
			break;

			default: assert(0); break;
		}
	}

	uint32_t cbv_descriptor_offset = 0;
	uint32_t srv_descriptor_offset = cbv_descriptor_offset + result.num_cbv_descriptors;
	uint32_t uav_descriptor_offset = srv_descriptor_offset + result.num_srv_descriptors;
	uint32_t sampler_descriptor_offset = uav_descriptor_offset + result.num_uav_descriptors;

	result.descriptors = (DirectX12_DescriptorInfo *)malloc(num_entries * sizeof(DirectX12_DescriptorInfo));

	for (uint32_t i = 0; i < num_entries; ++i)
	{
		uint32_t index = 0;
		D3D12_DESCRIPTOR_RANGE_TYPE type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
		D3D12_ROOT_PARAMETER_TYPE root_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;

		switch (entries[i].type)
		{
			case OPAL_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
			{
				index = cbv_descriptor_offset++;
				type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER_READONLY:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_1D:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_2D:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_2D_ARRAY:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_CUBE:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_CUBE_ARRAY:
			case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_3D:
			case OPAL_DESCRIPTOR_TYPE_MULTISAMPLED_TEXTURE_2D:
			case OPAL_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE:
			{
				index = srv_descriptor_offset++;
				type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_1D:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_2D:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_2D_ARRAY:
			case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_3D:
			{
				index = uav_descriptor_offset++;
				type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
			}
			break;

			case OPAL_DESCRIPTOR_TYPE_SAMPLER:
			case OPAL_DESCRIPTOR_TYPE_COMPARE_SAMPLER:
			{
				index = sampler_descriptor_offset++;
				type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
			}
			break;

			default: assert(0); break;
		}

		result.descriptors[index].opal_type = entries[i].type;
		result.descriptors[index].api_type = type;
		result.descriptors[index].root_type = root_type;
		result.descriptors[index].binding = entries[i].binding;
	}

	if (dynamic)
		qsort(result.descriptors, num_entries, sizeof(DirectX12_DescriptorInfo), directx12_compareDescriptorBindings);

	*descriptor_set_layout = (Opal_DescriptorSetLayout)opal_poolAddElement(&device_ptr->descriptor_set_layouts, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreatePipelineLayout(Opal_Device this, const Opal_PipelineLayoutDesc *desc, Opal_PipelineLayout *pipeline_layout)
{
	assert(this);
	assert(desc);
	assert(desc->num_descriptor_set_layouts == 0 || desc->descriptor_set_layouts);
	assert(pipeline_layout);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Device *d3d12_device = device_ptr->device;

	uint32_t num_descriptor_set_layouts = desc->num_descriptor_set_layouts;
	const Opal_DescriptorSetLayout *descriptor_set_layouts = desc->descriptor_set_layouts;

	uint32_t dynamic_set_index = UINT32_MAX;
	uint32_t num_dynamic_descriptors = 0;

	uint32_t num_resource_descriptors = 0;
	uint32_t num_resource_tables = 0;

	uint32_t num_sampler_descriptors = 0;
	uint32_t num_sampler_tables = 0;

	uint32_t *layout_table_offsets = NULL;
	const DirectX12_DescriptorSetLayout *dynamic_layout_ptr = NULL;

	if (num_descriptor_set_layouts > 0)
	{
		layout_table_offsets = (uint32_t *)malloc(sizeof(uint32_t) * num_descriptor_set_layouts * 2);
		memset(layout_table_offsets, UINT32_MAX, sizeof(uint32_t) * num_descriptor_set_layouts * 2);
	}

	for (uint32_t i = 0; i < num_descriptor_set_layouts; ++i)
	{
		DirectX12_DescriptorSetLayout *layout_ptr = (DirectX12_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)descriptor_set_layouts[i]);
		assert(layout_ptr);
		assert((layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) == 0);

		uint32_t num_set_resource_descriptors = 0;
		num_set_resource_descriptors += layout_ptr->num_cbv_descriptors;
		num_set_resource_descriptors += layout_ptr->num_srv_descriptors;
		num_set_resource_descriptors += layout_ptr->num_uav_descriptors;

		uint32_t num_set_sampler_descriptors = layout_ptr->num_sampler_descriptors;

		if (num_set_resource_descriptors > 0)
			layout_table_offsets[i * 2 + 0] = num_resource_tables++;

		if (num_set_sampler_descriptors > 0)
			layout_table_offsets[i * 2 + 1] = num_sampler_tables++;

		num_resource_descriptors += num_set_resource_descriptors;
		num_sampler_descriptors += num_set_sampler_descriptors;
	}

	for (uint32_t i = 0; i < num_descriptor_set_layouts; ++i)
	{
		uint32_t index = i * 2 + 1;
		uint32_t offset = layout_table_offsets[index];

		if (offset != UINT32_MAX)
			layout_table_offsets[index] += num_resource_tables;
	}

	if (desc->dynamic_descriptor_set_layout != OPAL_NULL_HANDLE)
	{
		dynamic_layout_ptr = (const DirectX12_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)desc->dynamic_descriptor_set_layout);
		assert(dynamic_layout_ptr);
		assert((dynamic_layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0);

		dynamic_set_index = num_descriptor_set_layouts;

		num_dynamic_descriptors += dynamic_layout_ptr->num_cbv_descriptors;
		num_dynamic_descriptors += dynamic_layout_ptr->num_srv_descriptors;
		num_dynamic_descriptors += dynamic_layout_ptr->num_uav_descriptors;
	}

	uint32_t num_parameters = num_resource_tables + num_sampler_tables + num_dynamic_descriptors;

	D3D12_ROOT_PARAMETER *parameters = NULL;
	D3D12_DESCRIPTOR_RANGE *ranges = NULL;

	if (num_parameters > 0)
	{
		opal_bumpReset(&device_ptr->bump);
		uint32_t parameters_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(D3D12_ROOT_PARAMETER) * num_parameters);
		uint32_t ranges_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(D3D12_DESCRIPTOR_RANGE) * (num_resource_descriptors + num_sampler_descriptors));

		parameters = (D3D12_ROOT_PARAMETER *)(device_ptr->bump.data + parameters_offset);
		ranges = (D3D12_DESCRIPTOR_RANGE *)(device_ptr->bump.data + ranges_offset);
	}

	D3D12_ROOT_PARAMETER *current_parameter = parameters;
	for (uint32_t i = 0; i < num_descriptor_set_layouts; ++i)
	{
		DirectX12_DescriptorSetLayout *layout_ptr = (DirectX12_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)descriptor_set_layouts[i]);
		assert(layout_ptr);

		uint32_t num_set_resource_descriptors = 0;
		num_set_resource_descriptors += layout_ptr->num_cbv_descriptors;
		num_set_resource_descriptors += layout_ptr->num_srv_descriptors;
		num_set_resource_descriptors += layout_ptr->num_uav_descriptors;

		if (num_set_resource_descriptors == 0)
			continue;

		assert(layout_ptr->descriptors);
		const DirectX12_DescriptorInfo *current_descriptor = layout_ptr->descriptors;

		for (uint32_t j = 0; j < num_set_resource_descriptors; ++j)
		{
			assert(current_descriptor->root_type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE);

			D3D12_DESCRIPTOR_RANGE *current_range = &ranges[j];
			current_range->RangeType = current_descriptor->api_type;
			current_range->NumDescriptors = 1;
			current_range->BaseShaderRegister = current_descriptor->binding;
			current_range->RegisterSpace = i;
			current_range->OffsetInDescriptorsFromTableStart = j;

			current_descriptor++;
		}

		current_parameter->ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		current_parameter->ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		current_parameter->DescriptorTable.NumDescriptorRanges = num_set_resource_descriptors;
		current_parameter->DescriptorTable.pDescriptorRanges = ranges;

		current_parameter++;
		ranges += num_set_resource_descriptors;
	}

	for (uint32_t i = 0; i < num_descriptor_set_layouts; ++i)
	{
		DirectX12_DescriptorSetLayout *layout_ptr = (DirectX12_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)descriptor_set_layouts[i]);
		assert(layout_ptr);

		uint32_t num_set_sampler_descriptors = layout_ptr->num_sampler_descriptors;

		if (num_set_sampler_descriptors == 0)
			continue;

		uint32_t offset = 0;
		offset += layout_ptr->num_cbv_descriptors;
		offset += layout_ptr->num_srv_descriptors;
		offset += layout_ptr->num_uav_descriptors;

		assert(layout_ptr->descriptors);
		const DirectX12_DescriptorInfo *current_descriptor = layout_ptr->descriptors + offset;

		for (uint32_t j = 0; j < num_set_sampler_descriptors; ++j)
		{
			assert(current_descriptor->root_type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE);
			assert(current_descriptor->api_type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER);

			D3D12_DESCRIPTOR_RANGE *current_range = &ranges[j];
			current_range->RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
			current_range->NumDescriptors = 1;
			current_range->BaseShaderRegister = current_descriptor->binding;
			current_range->RegisterSpace = i;
			current_range->OffsetInDescriptorsFromTableStart = j;

			current_descriptor++;
		}

		current_parameter->ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		current_parameter->ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		current_parameter->DescriptorTable.NumDescriptorRanges = num_set_sampler_descriptors;
		current_parameter->DescriptorTable.pDescriptorRanges = ranges;

		current_parameter++;
		ranges += num_set_sampler_descriptors;
	}

	for (uint32_t i = 0; i < num_dynamic_descriptors; ++i)
	{
		const DirectX12_DescriptorInfo *current_descriptor = &dynamic_layout_ptr->descriptors[i];

		switch (current_descriptor->api_type)
		{
			case D3D12_DESCRIPTOR_RANGE_TYPE_CBV: current_parameter->ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; break;
			case D3D12_DESCRIPTOR_RANGE_TYPE_SRV: current_parameter->ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; break;
			case D3D12_DESCRIPTOR_RANGE_TYPE_UAV: current_parameter->ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; break;
			default: assert(0); break;
		}

		current_parameter->ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		current_parameter->Descriptor.RegisterSpace = dynamic_set_index;
		current_parameter->Descriptor.ShaderRegister = current_descriptor->binding;

		current_parameter++;
	}

	D3D12_ROOT_SIGNATURE_DESC layout_info = {0};
	layout_info.NumParameters = num_parameters;
	layout_info.pParameters = parameters;
	layout_info.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

	ID3DBlob *blob = NULL;
	HRESULT hr = opal_d3d12SerializeRootSignature(&layout_info, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, NULL);

	if (!SUCCEEDED(hr))
	{
		free(layout_table_offsets);
		return directx12_checkResult(device_ptr, hr);
	}

	const void *data = ID3D10Blob_GetBufferPointer(blob);
	SIZE_T size = ID3D10Blob_GetBufferSize(blob);

	ID3D12RootSignature *d3d12_root_signature = NULL;

	hr = ID3D12Device_CreateRootSignature(d3d12_device, 0, data, size, &IID_ID3D12RootSignature, &d3d12_root_signature);
	ID3D10Blob_Release(blob);

	if (!SUCCEEDED(hr))
	{
		free(layout_table_offsets);
		return directx12_checkResult(device_ptr, hr);
	}

	DirectX12_PipelineLayout result = {0};
	result.root_signature = d3d12_root_signature;

	if (num_descriptor_set_layouts > 0)
	{
		result.num_layout_table_offsets = num_descriptor_set_layouts * 2;
		result.layout_table_offsets = layout_table_offsets;
	}

	result.dynamic_offset = num_resource_tables + num_sampler_tables;
	result.num_dynamic_descriptors = num_dynamic_descriptors;

	*pipeline_layout = (Opal_PipelineLayout)opal_poolAddElement(&device_ptr->pipeline_layouts, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateGraphicsPipeline(Opal_Device this, const Opal_GraphicsPipelineDesc *desc, Opal_GraphicsPipeline *pipeline)
{
	assert(this);
	assert(desc);
	assert(pipeline);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Device *d3d12_device = device_ptr->device;

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline_info = {0};

	// pipeline layout
	DirectX12_PipelineLayout *pipeline_layout_ptr = (DirectX12_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)desc->pipeline_layout);
	assert(pipeline_layout_ptr);

	pipeline_info.pRootSignature = pipeline_layout_ptr->root_signature;

	// shaders
	Opal_Shader shaders[5] =
	{
		desc->vertex_function.shader,
		desc->tessellation_control_function.shader,
		desc->tessellation_evaluation_function.shader,
		desc->geometry_function.shader,
		desc->fragment_function.shader,
	};

	D3D12_SHADER_BYTECODE *shader_bytecodes[5] =
	{
		&pipeline_info.VS,
		&pipeline_info.HS,
		&pipeline_info.DS,
		&pipeline_info.GS,
		&pipeline_info.PS,
	};

	uint32_t num_shaders = sizeof(shaders) / sizeof(shaders[0]);
	for (uint32_t i = 0; i < num_shaders; ++i)
	{
		DirectX12_Shader *shader_ptr = (DirectX12_Shader *)opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)shaders[i]);
		if (shader_ptr == NULL)
			continue;

		shader_bytecodes[i]->pShaderBytecode = shader_ptr->data;
		shader_bytecodes[i]->BytecodeLength = shader_ptr->size;
	}


	// blend state
	for (uint32_t i = 0; i < desc->num_color_attachments; ++i)
	{
		D3D12_RENDER_TARGET_BLEND_DESC *blend_state = &pipeline_info.BlendState.RenderTarget[i];
		const Opal_BlendState *opal_blend_state = &desc->color_blend_states[i];

		blend_state->BlendEnable = opal_blend_state->enable;
		blend_state->SrcBlend = directx12_helperToBlendFactor(opal_blend_state->src_color);
		blend_state->DestBlend = directx12_helperToBlendFactor(opal_blend_state->dst_color);
		blend_state->BlendOp = directx12_helperToBlendOp(opal_blend_state->color_op);
		blend_state->SrcBlendAlpha = directx12_helperToBlendFactor(opal_blend_state->src_alpha);
		blend_state->DestBlendAlpha = directx12_helperToBlendFactor(opal_blend_state->dst_alpha);
		blend_state->BlendOpAlpha = directx12_helperToBlendOp(opal_blend_state->alpha_op);
		blend_state->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	}

	// render target state
	pipeline_info.NumRenderTargets = desc->num_color_attachments;

	for (uint32_t i = 0; i < desc->num_color_attachments; ++i)
		pipeline_info.RTVFormats[i] = directx12_helperToDXGITextureFormat(desc->color_attachment_formats[i]);

	if (desc->depth_stencil_attachment_format)
		pipeline_info.DSVFormat = directx12_helperToDXGITextureFormat(*desc->depth_stencil_attachment_format);

	pipeline_info.SampleMask = 0xFFFFFFFF;
	
	// rasterizer state
	pipeline_info.PrimitiveTopologyType = directx12_helperToPrimitiveTopologyType(desc->primitive_type);
	pipeline_info.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pipeline_info.RasterizerState.CullMode = directx12_helperToCullMode(desc->cull_mode);
	pipeline_info.RasterizerState.FrontCounterClockwise = (desc->front_face == OPAL_FRONT_FACE_COUNTER_CLOCKWISE);

	// multisample state
	pipeline_info.RasterizerState.MultisampleEnable = (desc->rasterization_samples != OPAL_SAMPLES_1);
	pipeline_info.SampleDesc.Count = directx12_helperToSampleCount(desc->rasterization_samples);

	// depthstencil state
	pipeline_info.DepthStencilState.DepthEnable = desc->depth_enable;
	pipeline_info.DepthStencilState.DepthWriteMask = desc->depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : 0;
	pipeline_info.DepthStencilState.DepthFunc = directx12_helperToComparisonFunc(desc->depth_compare_op);
	pipeline_info.DepthStencilState.StencilEnable = desc->stencil_enable;
	pipeline_info.DepthStencilState.StencilReadMask = (UINT8)desc->stencil_read_mask;
	pipeline_info.DepthStencilState.StencilWriteMask = (UINT8)desc->stencil_write_mask;
	pipeline_info.DepthStencilState.FrontFace.StencilFailOp = directx12_helperToStencilOp(desc->stencil_front.fail_op);
	pipeline_info.DepthStencilState.FrontFace.StencilDepthFailOp = directx12_helperToStencilOp(desc->stencil_front.depth_fail_op);
	pipeline_info.DepthStencilState.FrontFace.StencilPassOp = directx12_helperToStencilOp(desc->stencil_front.pass_op);
	pipeline_info.DepthStencilState.FrontFace.StencilFunc = directx12_helperToComparisonFunc(desc->stencil_front.compare_op);
	pipeline_info.DepthStencilState.BackFace.StencilFailOp = directx12_helperToStencilOp(desc->stencil_back.fail_op);
	pipeline_info.DepthStencilState.BackFace.StencilDepthFailOp = directx12_helperToStencilOp(desc->stencil_back.depth_fail_op);
	pipeline_info.DepthStencilState.BackFace.StencilPassOp = directx12_helperToStencilOp(desc->stencil_back.pass_op);
	pipeline_info.DepthStencilState.BackFace.StencilFunc = directx12_helperToComparisonFunc(desc->stencil_back.compare_op);

	// vertex input state
	uint32_t num_vertex_attributes = 0;
	for (uint32_t i = 0; i < desc->num_vertex_streams; ++i)
		num_vertex_attributes += desc->vertex_streams[i].num_vertex_attributes;

	opal_bumpReset(&device_ptr->bump);
	uint32_t vertex_attributes_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(D3D12_INPUT_ELEMENT_DESC) * num_vertex_attributes);

	D3D12_INPUT_ELEMENT_DESC *vertex_attributes = (D3D12_INPUT_ELEMENT_DESC *)(device_ptr->bump.data + vertex_attributes_offset);

	uint32_t num_attributes = 0;
	for (uint32_t i = 0; i < desc->num_vertex_streams; ++i)
	{
		const Opal_VertexStream *vertex_stream = &desc->vertex_streams[i];
		for (uint32_t j = 0; j < vertex_stream->num_vertex_attributes; ++j)
		{
			const Opal_VertexAttribute *vertex_attribute = &vertex_stream->attributes[j];

			vertex_attributes[num_attributes].SemanticName = "LOCATION";
			vertex_attributes[num_attributes].SemanticIndex = num_attributes;
			vertex_attributes[num_attributes].Format = directx12_helperToDXGIVertexFormat(vertex_attribute->format);
			vertex_attributes[num_attributes].InputSlot = i;
			vertex_attributes[num_attributes].AlignedByteOffset = vertex_attribute->offset;
			vertex_attributes[num_attributes].InputSlotClass = directx12_helperToInputSlotClass(vertex_stream->rate);
			vertex_attributes[num_attributes].InstanceDataStepRate = directx12_helperToInstanceDataStepRate(vertex_stream->rate);
			num_attributes++;
		}
	}

	pipeline_info.InputLayout.NumElements = num_attributes;
	pipeline_info.InputLayout.pInputElementDescs = vertex_attributes;

	if (desc->primitive_type == OPAL_PRIMITIVE_TYPE_LINE_STRIP || desc->primitive_type == OPAL_PRIMITIVE_TYPE_TRIANGLE_STRIP)
		pipeline_info.IBStripCutValue = directx12_helperToStripCutValue(desc->strip_index_format);

	ID3D12PipelineState *d3d12_pipeline_state = NULL;
	HRESULT hr = ID3D12Device_CreateGraphicsPipelineState(d3d12_device, &pipeline_info, &IID_ID3D12PipelineState, &d3d12_pipeline_state);
	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	DirectX12_GraphicsPipeline result = {0};
	result.pipeline_state = d3d12_pipeline_state;
	result.primitive_topology = directx12_helperToPrimitiveTopology(desc->primitive_type);

	*pipeline = (Opal_DescriptorSetLayout)opal_poolAddElement(&device_ptr->graphics_pipelines, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateMeshletPipeline(Opal_Device this, const Opal_MeshletPipelineDesc *desc, Opal_GraphicsPipeline *pipeline)
{
	assert(this);
	assert(desc);
	assert(pipeline);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Device *d3d12_device = device_ptr->device;

	DirectX12_PipelineLayout *pipeline_layout_ptr = (DirectX12_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)desc->pipeline_layout);
	assert(pipeline_layout_ptr);

	ID3D12Device2 *d3d12_device2 = NULL;
	HRESULT hr = ID3D12Device_QueryInterface(d3d12_device, &IID_ID3D12Device2, &d3d12_device2);
	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	// shaders
	Opal_Shader shaders[3] =
	{
		desc->mesh_function.shader,
		desc->task_function.shader,
		desc->fragment_function.shader,
	};

	D3D12_SHADER_BYTECODE shader_bytecodes[3] = {0};

	uint32_t num_shaders = sizeof(shaders) / sizeof(shaders[0]);
	for (uint32_t i = 0; i < num_shaders; ++i)
	{
		DirectX12_Shader *shader_ptr = (DirectX12_Shader *)opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)shaders[i]);
		if (shader_ptr == NULL)
			continue;

		shader_bytecodes[i].pShaderBytecode = shader_ptr->data;
		shader_bytecodes[i].BytecodeLength = shader_ptr->size;
	}

	// blend state
	D3D12_BLEND_DESC blend_state = {0};
	for (uint32_t i = 0; i < desc->num_color_attachments; ++i)
	{
		D3D12_RENDER_TARGET_BLEND_DESC *target_blend_state = &blend_state.RenderTarget[i];
		const Opal_BlendState *opal_blend_state = &desc->color_blend_states[i];

		target_blend_state->BlendEnable = opal_blend_state->enable;
		target_blend_state->SrcBlend = directx12_helperToBlendFactor(opal_blend_state->src_color);
		target_blend_state->DestBlend = directx12_helperToBlendFactor(opal_blend_state->dst_color);
		target_blend_state->BlendOp = directx12_helperToBlendOp(opal_blend_state->color_op);
		target_blend_state->SrcBlendAlpha = directx12_helperToBlendFactor(opal_blend_state->src_alpha);
		target_blend_state->DestBlendAlpha = directx12_helperToBlendFactor(opal_blend_state->dst_alpha);
		target_blend_state->BlendOpAlpha = directx12_helperToBlendOp(opal_blend_state->alpha_op);
		target_blend_state->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	}

	// render target state
	typedef struct DirectX12_ColorTargets_t
	{
		DXGI_FORMAT target_formats[8];
		UINT num_targets;
	} DirectX12_ColorTargets;

	DirectX12_ColorTargets color_target_states = {0};
	color_target_states.num_targets = desc->num_color_attachments;

	for (uint32_t i = 0; i < desc->num_color_attachments; ++i)
		color_target_states.target_formats[i] = directx12_helperToDXGITextureFormat(desc->color_attachment_formats[i]);

	DXGI_FORMAT depth_target_state = {0};
	if (desc->depth_stencil_attachment_format)
		depth_target_state = directx12_helperToDXGITextureFormat(*desc->depth_stencil_attachment_format);

	// primitive topology state
	D3D12_PRIMITIVE_TOPOLOGY_TYPE primitive_topology_type = directx12_helperToPrimitiveTopologyType(desc->primitive_type);
	
	// rasterizer state
	D3D12_RASTERIZER_DESC rasterizer_state = {0};
	rasterizer_state.FillMode = D3D12_FILL_MODE_SOLID;
	rasterizer_state.CullMode = directx12_helperToCullMode(desc->cull_mode);
	rasterizer_state.FrontCounterClockwise = (desc->front_face == OPAL_FRONT_FACE_COUNTER_CLOCKWISE);
	rasterizer_state.MultisampleEnable = (desc->rasterization_samples != OPAL_SAMPLES_1);
	
	// multisample state
	UINT sample_mask = 0xFFFFFFFF;
	DXGI_SAMPLE_DESC sample_desc = { directx12_helperToSampleCount(desc->rasterization_samples), 0 };

	// depthstencil state
	D3D12_DEPTH_STENCIL_DESC depth_stencil_state = {0};
	depth_stencil_state.DepthEnable = desc->depth_enable;
	depth_stencil_state.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	depth_stencil_state.DepthFunc = directx12_helperToComparisonFunc(desc->depth_compare_op);
	depth_stencil_state.StencilEnable = desc->stencil_enable;
	depth_stencil_state.StencilReadMask = (UINT8)desc->stencil_read_mask;
	depth_stencil_state.StencilWriteMask = (UINT8)desc->stencil_write_mask;
	depth_stencil_state.FrontFace.StencilFailOp = directx12_helperToStencilOp(desc->stencil_front.fail_op);
	depth_stencil_state.FrontFace.StencilDepthFailOp = directx12_helperToStencilOp(desc->stencil_front.depth_fail_op);
	depth_stencil_state.FrontFace.StencilPassOp = directx12_helperToStencilOp(desc->stencil_front.pass_op);
	depth_stencil_state.FrontFace.StencilFunc = directx12_helperToComparisonFunc(desc->stencil_front.compare_op);
	depth_stencil_state.BackFace.StencilFailOp = directx12_helperToStencilOp(desc->stencil_back.fail_op);
	depth_stencil_state.BackFace.StencilDepthFailOp = directx12_helperToStencilOp(desc->stencil_back.depth_fail_op);
	depth_stencil_state.BackFace.StencilPassOp = directx12_helperToStencilOp(desc->stencil_back.pass_op);
	depth_stencil_state.BackFace.StencilFunc = directx12_helperToComparisonFunc(desc->stencil_back.compare_op);

	// fill stream
	typedef struct DirectX12_PipelineStreamSubobject_t
	{
		D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
		void *ptr;
		uint32_t size;	
	} DirectX12_PipelineStreamSubobject;

	DirectX12_PipelineStreamSubobject subobjects[] =
	{
		{ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, pipeline_layout_ptr->root_signature, sizeof(ID3D12RootSignature *) },
		{ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, &shader_bytecodes[0], sizeof(D3D12_SHADER_BYTECODE) },
		{ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, &shader_bytecodes[1], sizeof(D3D12_SHADER_BYTECODE) },
		{ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, &shader_bytecodes[2], sizeof(D3D12_SHADER_BYTECODE) },
		{ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, &blend_state, sizeof(D3D12_BLEND_DESC) },
		{ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, &sample_mask, sizeof(UINT) },
		{ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, &rasterizer_state, sizeof(D3D12_RASTERIZER_DESC) },
		{ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, &depth_stencil_state, sizeof(D3D12_DEPTH_STENCIL_DESC) },
		{ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, &primitive_topology_type, sizeof(D3D12_PRIMITIVE_TOPOLOGY_TYPE) },
		{ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, &color_target_states, sizeof(DirectX12_ColorTargets) },
		{ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, &depth_stencil_state, sizeof(DXGI_FORMAT) },
		{ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, &sample_desc, sizeof(DXGI_SAMPLE_DESC) },
	};

	uint32_t num_subobjects = sizeof(subobjects) / sizeof(DirectX12_PipelineStreamSubobject);

	opal_bumpReset(&device_ptr->bump);
	uint32_t alignment = sizeof(void *);
	uint32_t size = 0;

	uint32_t type_aligned_size = alignUp(sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE), alignment);
	for (uint32_t i = 0; i < num_subobjects; ++i)
	{
		uint32_t data_aligned_size = alignUp(subobjects[i].size, alignment);
		uint32_t offset = opal_bumpAlloc(&device_ptr->bump, type_aligned_size + data_aligned_size);

		memcpy(device_ptr->bump.data + offset, &subobjects[i].type, sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE));

		offset += type_aligned_size;
		memcpy(device_ptr->bump.data + offset, subobjects[i].ptr, subobjects[i].size);

		size += type_aligned_size;
		size += data_aligned_size;
	}

	D3D12_PIPELINE_STATE_STREAM_DESC pso_desc = {0};
	pso_desc.pPipelineStateSubobjectStream = device_ptr->bump.data;
	pso_desc.SizeInBytes = size;

	ID3D12PipelineState *d3d12_pipeline_state = NULL;
	hr = ID3D12Device2_CreatePipelineState(d3d12_device2, &pso_desc, &IID_ID3D12PipelineState, &d3d12_pipeline_state);
	ID3D12Device2_Release(d3d12_device2);

	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	DirectX12_GraphicsPipeline result = {0};
	result.pipeline_state = d3d12_pipeline_state;
	result.primitive_topology = directx12_helperToPrimitiveTopology(desc->primitive_type);

	*pipeline = (Opal_DescriptorSetLayout)opal_poolAddElement(&device_ptr->graphics_pipelines, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateComputePipeline(Opal_Device this, const Opal_ComputePipelineDesc *desc, Opal_ComputePipeline *pipeline)
{
	assert(this);
	assert(desc);
	assert(pipeline);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Device *d3d12_device = device_ptr->device;

	DirectX12_PipelineLayout *pipeline_layout_ptr = (DirectX12_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)desc->pipeline_layout);
	assert(pipeline_layout_ptr);

	DirectX12_Shader *shader_ptr = (DirectX12_Shader *)opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->compute_function.shader);
	assert(shader_ptr);

	D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_info = {0};
	pipeline_info.pRootSignature = pipeline_layout_ptr->root_signature;
	pipeline_info.CS.pShaderBytecode = shader_ptr->data;
	pipeline_info.CS.BytecodeLength = shader_ptr->size;

	ID3D12PipelineState *d3d12_pipeline_state = NULL;
	HRESULT hr = ID3D12Device_CreateComputePipelineState(d3d12_device, &pipeline_info, &IID_ID3D12PipelineState, &d3d12_pipeline_state);
	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	DirectX12_ComputePipeline result = {0};
	result.pipeline_state = d3d12_pipeline_state;

	*pipeline = (Opal_DescriptorSetLayout)opal_poolAddElement(&device_ptr->compute_pipelines, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateRaytracePipeline(Opal_Device this, const Opal_RaytracePipelineDesc *desc, Opal_RaytracePipeline *pipeline)
{
	assert(this);
	assert(desc);
	assert(pipeline);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	ID3D12Device *d3d12_device = device_ptr->device;

	DirectX12_PipelineLayout *pipeline_layout_ptr = (DirectX12_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)desc->pipeline_layout);
	assert(pipeline_layout_ptr);

	uint32_t max_shaders = desc->num_raygen_functions + desc->num_miss_functions + desc->num_intersection_functions * 3;
	uint32_t max_intersection_groups = desc->num_intersection_functions;
	uint32_t max_subobjects = 3 + max_shaders + max_intersection_groups;
	uint32_t num_shaders = 0;
	uint32_t num_intersection_groups = 0;
	uint32_t num_subobjects = 0;

	typedef struct ShaderStage_t
	{
		D3D12_DXIL_LIBRARY_DESC desc;
		D3D12_EXPORT_DESC export;
		WCHAR id[16];
	} ShaderStage;

	typedef struct ShaderIntersectionGroupStage_t
	{
		D3D12_HIT_GROUP_DESC desc;
		WCHAR id[16];
	} ShaderIntersectionGroupStage;

	uint32_t name_buffer_size = 0;

	opal_bumpReset(&device_ptr->bump);
	uint32_t name_lenghts_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(int) * max_shaders);
	int *name_lengths = (int *)(device_ptr->bump.data + name_lenghts_offset);

	for (uint32_t i = 0; i < desc->num_raygen_functions; ++i)
	{
		assert(desc->raygen_functions[i].name);

		int size = MultiByteToWideChar(CP_UTF8, 0, desc->raygen_functions[i].name, -1, NULL, 0);

		*name_lengths++ = size;
		name_buffer_size += size;
		name_buffer_size++;
	}

	for (uint32_t i = 0; i < desc->num_miss_functions; ++i)
	{
		assert(desc->miss_functions[i].name);

		int size = MultiByteToWideChar(CP_UTF8, 0, desc->miss_functions[i].name, -1, NULL, 0);

		*name_lengths++ = size;
		name_buffer_size += size;
		name_buffer_size++;
	}

	for (uint32_t i = 0; i < desc->num_intersection_functions; ++i)
	{
		Opal_PoolHandle anyhit_shader_handle = (Opal_PoolHandle)desc->intersection_functions[i].anyhit_function.shader;
		Opal_PoolHandle closesthit_shader_handle = (Opal_PoolHandle)desc->intersection_functions[i].closesthit_function.shader;
		Opal_PoolHandle intersection_shader_handle = (Opal_PoolHandle)desc->intersection_functions[i].intersection_function.shader;

		assert(anyhit_shader_handle != OPAL_NULL_HANDLE || closesthit_shader_handle != OPAL_NULL_HANDLE || intersection_shader_handle != OPAL_NULL_HANDLE);

		if (anyhit_shader_handle != OPAL_NULL_HANDLE)
		{
			assert(desc->intersection_functions[i].anyhit_function.name);

			int size = MultiByteToWideChar(CP_UTF8, 0, desc->intersection_functions[i].anyhit_function.name, -1, NULL, 0);

			*name_lengths++ = size;
			name_buffer_size += size;
			name_buffer_size++;
		}

		if (closesthit_shader_handle != OPAL_NULL_HANDLE)
		{
			assert(desc->intersection_functions[i].closesthit_function.name);

			int size = MultiByteToWideChar(CP_UTF8, 0, desc->intersection_functions[i].closesthit_function.name, -1, NULL, 0);

			*name_lengths++ = size;
			name_buffer_size += size;
			name_buffer_size++;
		}

		if (intersection_shader_handle != OPAL_NULL_HANDLE)
		{
			assert(desc->intersection_functions[i].intersection_function.name);

			int size = MultiByteToWideChar(CP_UTF8, 0, desc->intersection_functions[i].intersection_function.name, -1, NULL, 0);

			*name_lengths++ = size;
			name_buffer_size += size;
			name_buffer_size++;
		}
	}

	uint32_t names_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(WCHAR) * name_buffer_size);
	uint32_t subobjects_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(D3D12_STATE_SUBOBJECT) * max_subobjects);
	uint32_t shaders_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(ShaderStage) * max_shaders);
	uint32_t intersection_groups_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(ShaderIntersectionGroupStage) * max_intersection_groups);

	name_lengths = (int *)(device_ptr->bump.data + name_lenghts_offset);
	WCHAR *names = (WCHAR *)(device_ptr->bump.data + names_offset);
	D3D12_STATE_SUBOBJECT *subobjects = (D3D12_STATE_SUBOBJECT *)(device_ptr->bump.data + subobjects_offset);
	ShaderStage *shaders = (ShaderStage *)(device_ptr->bump.data + shaders_offset);
	ShaderIntersectionGroupStage *intersection_groups = (ShaderIntersectionGroupStage *)(device_ptr->bump.data + intersection_groups_offset);

	memset(names, 0, sizeof(WCHAR) * name_buffer_size);
	memset(subobjects, 0, sizeof(D3D12_STATE_SUBOBJECT) * max_subobjects);
	memset(shaders, 0, sizeof(ShaderStage) * max_shaders);
	memset(intersection_groups, 0, sizeof(ShaderIntersectionGroupStage) * max_intersection_groups);

	// root signature
	D3D12_GLOBAL_ROOT_SIGNATURE global_root_signature =
	{
		pipeline_layout_ptr->root_signature,
	};

	subobjects[num_subobjects++] = (D3D12_STATE_SUBOBJECT){ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &global_root_signature };

	// shader config
	D3D12_RAYTRACING_SHADER_CONFIG shader_config =
	{
		desc->max_ray_payload_size,
		desc->max_hit_attribute_size,
	};

	subobjects[num_subobjects++] = (D3D12_STATE_SUBOBJECT){ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &shader_config };

	// pipeline config
	D3D12_RAYTRACING_PIPELINE_CONFIG pipeline_config =
	{
		desc->max_recursion_depth,
	};

	subobjects[num_subobjects++] = (D3D12_STATE_SUBOBJECT){ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pipeline_config };

	for (uint32_t i = 0; i < desc->num_raygen_functions; ++i)
	{
		DirectX12_Shader *shader_ptr = opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->raygen_functions[i].shader);
		assert(shader_ptr);

		ShaderStage *shader = &shaders[num_shaders++];

		StringCbPrintfW(shader->id, 16 * sizeof(WCHAR), L"rgen%d", num_shaders - 1);

		int size = *name_lengths++;
		MultiByteToWideChar(CP_UTF8, 0, desc->raygen_functions[i].name, -1, names, size);

		shader->export.Name = shader->id;
		shader->export.ExportToRename = names;

		shader->desc.DXILLibrary.pShaderBytecode = shader_ptr->data;
		shader->desc.DXILLibrary.BytecodeLength = shader_ptr->size;
		shader->desc.NumExports = 1;
		shader->desc.pExports = &shader->export;

		subobjects[num_subobjects++] = (D3D12_STATE_SUBOBJECT){ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &shader->desc };
		names += size;
		names++;
	}

	for (uint32_t i = 0; i < desc->num_miss_functions; ++i)
	{
		DirectX12_Shader *shader_ptr = opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->miss_functions[i].shader);
		assert(shader_ptr);

		ShaderStage *shader = &shaders[num_shaders++];

		StringCbPrintfW(shader->id, 16 * sizeof(WCHAR), L"rmiss%d", num_shaders - 1);

		int size = *name_lengths++;
		MultiByteToWideChar(CP_UTF8, 0, desc->miss_functions[i].name, -1, names, size);

		shader->export.Name = shader->id;
		shader->export.ExportToRename = names;

		shader->desc.DXILLibrary.pShaderBytecode = shader_ptr->data;
		shader->desc.DXILLibrary.BytecodeLength = shader_ptr->size;
		shader->desc.NumExports = 1;
		shader->desc.pExports = &shader->export;

		subobjects[num_subobjects++] = (D3D12_STATE_SUBOBJECT){ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &shader->desc };
		names += size;
		names++;
	}

	for (uint32_t i = 0; i < desc->num_intersection_functions; ++i)
	{
		DirectX12_Shader *anyhit_shader_ptr = opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->intersection_functions[i].anyhit_function.shader);
		DirectX12_Shader *closesthit_shader_ptr = opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->intersection_functions[i].closesthit_function.shader);
		DirectX12_Shader *intersection_shader_ptr = opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->intersection_functions[i].intersection_function.shader);

		assert(anyhit_shader_ptr || closesthit_shader_ptr || intersection_shader_ptr);

		ShaderIntersectionGroupStage *intersection_group = &intersection_groups[num_intersection_groups++];

		StringCbPrintfW(intersection_group->id, 16 * sizeof(WCHAR), L"intersection_group%d", num_intersection_groups - 1);

		intersection_group->desc.HitGroupExport = intersection_group->id;
		intersection_group->desc.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
		
		subobjects[num_subobjects++] = (D3D12_STATE_SUBOBJECT){ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &intersection_group->desc };

		if (anyhit_shader_ptr != NULL)
		{
			ShaderStage *shader = &shaders[num_shaders++];

			StringCbPrintfW(shader->id, 16 * sizeof(WCHAR), L"rahit%d", num_shaders - 1);
	
			int size = *name_lengths++;
			MultiByteToWideChar(CP_UTF8, 0, desc->intersection_functions[i].anyhit_function.name, -1, names, size);

			shader->export.Name = shader->id;
			shader->export.ExportToRename = names;
	
			shader->desc.DXILLibrary.pShaderBytecode = anyhit_shader_ptr->data;
			shader->desc.DXILLibrary.BytecodeLength = anyhit_shader_ptr->size;
			shader->desc.NumExports = 1;
			shader->desc.pExports = &shader->export;
	
			subobjects[num_subobjects++] = (D3D12_STATE_SUBOBJECT){ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &shader->desc };

			intersection_group->desc.AnyHitShaderImport = shader->id;
			names += size;
			names++;
		}

		if (closesthit_shader_ptr != NULL)
		{
			ShaderStage *shader = &shaders[num_shaders++];

			StringCbPrintfW(shader->id, 16 * sizeof(WCHAR), L"rchit%d", num_shaders - 1);
	
			int size = *name_lengths++;
			MultiByteToWideChar(CP_UTF8, 0, desc->intersection_functions[i].closesthit_function.name, -1, names, size);

			shader->export.Name = shader->id;
			shader->export.ExportToRename = names;
	
			shader->desc.DXILLibrary.pShaderBytecode = closesthit_shader_ptr->data;
			shader->desc.DXILLibrary.BytecodeLength = closesthit_shader_ptr->size;
			shader->desc.NumExports = 1;
			shader->desc.pExports = &shader->export;
	
			subobjects[num_subobjects++] = (D3D12_STATE_SUBOBJECT){ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &shader->desc };

			intersection_group->desc.ClosestHitShaderImport = shader->id;
			names += size;
			names++;
		}

		if (intersection_shader_ptr != NULL)
		{
			ShaderStage *shader = &shaders[num_shaders++];

			StringCbPrintfW(shader->id, 16 * sizeof(WCHAR), L"rint%d", num_shaders - 1);
	
			int size = *name_lengths++;
			MultiByteToWideChar(CP_UTF8, 0, desc->intersection_functions[i].intersection_function.name, -1, names, size);

			shader->export.Name = shader->id;
			shader->export.ExportToRename = names;
	
			shader->desc.DXILLibrary.pShaderBytecode = intersection_shader_ptr->data;
			shader->desc.DXILLibrary.BytecodeLength = intersection_shader_ptr->size;
			shader->desc.NumExports = 1;
			shader->desc.pExports = &shader->export;
	
			subobjects[num_subobjects++] = (D3D12_STATE_SUBOBJECT){ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &shader->desc };

			intersection_group->desc.IntersectionShaderImport = shader->id;
			intersection_group->desc.Type = D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE;
			names += size;
			names++;
		}
	}

	D3D12_STATE_OBJECT_DESC pso_desc = {0};
	pso_desc.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
	pso_desc.NumSubobjects = num_subobjects;
	pso_desc.pSubobjects = subobjects;

	ID3D12Device5 *d3d12_device5 = NULL;
	HRESULT hr = ID3D12Device_QueryInterface(d3d12_device, &IID_ID3D12Device5, &d3d12_device5);
	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	ID3D12StateObject *d3d12_state_object = NULL;
	hr = ID3D12Device5_CreateStateObject(d3d12_device5, &pso_desc, &IID_ID3D12StateObject, &d3d12_state_object);
	ID3D12Device5_Release(d3d12_device5);

	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	ID3D12StateObjectProperties *d3d12_state_properties = NULL;
	hr = ID3D12StateObject_QueryInterface(d3d12_state_object, &IID_ID3D12StateObjectProperties, &d3d12_state_properties);
	if (!SUCCEEDED(hr))
	{
		ID3D12StateObject_Release(d3d12_state_object);
		return directx12_checkResult(device_ptr, hr);
	}

	uint8_t *handles = (uint8_t *)malloc((desc->num_raygen_functions + desc->num_miss_functions + desc->num_intersection_functions) * D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
	uint8_t *current_handle = handles;

	for (uint32_t i = 0; i < desc->num_raygen_functions; ++i)
	{
		ShaderStage *shader = &shaders[i];

		void *ptr = ID3D12StateObjectProperties_GetShaderIdentifier(d3d12_state_properties, shader->id);
		assert(ptr);

		memcpy(current_handle, ptr, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
		current_handle += D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
	}

	uint32_t offset = desc->num_raygen_functions;
	for (uint32_t i = 0; i < desc->num_miss_functions; ++i)
	{
		ShaderStage *shader = &shaders[offset + i];

		void *ptr = ID3D12StateObjectProperties_GetShaderIdentifier(d3d12_state_properties, shader->id);
		assert(ptr);

		memcpy(current_handle, ptr, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
		current_handle += D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
	}

	for (uint32_t i = 0; i < desc->num_intersection_functions; ++i)
	{
		ShaderIntersectionGroupStage *intersection_group = &intersection_groups[i];

		void *ptr = ID3D12StateObjectProperties_GetShaderIdentifier(d3d12_state_properties, intersection_group->id);
		assert(ptr);

		memcpy(current_handle, ptr, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
		current_handle += D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
	}

	ID3D12StateObjectProperties_Release(d3d12_state_properties);

	DirectX12_RaytracePipeline result = {0};
	result.state_object = d3d12_state_object;
	result.num_raygen_handles = desc->num_raygen_functions;
	result.num_intersection_handles = desc->num_intersection_functions;
	result.num_miss_handles = desc->num_miss_functions;
	result.shader_handles = handles;

	*pipeline = (Opal_DescriptorSetLayout)opal_poolAddElement(&device_ptr->raytrace_pipelines, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCreateSwapchain(Opal_Device this, const Opal_SwapchainDesc *desc, Opal_Swapchain *swapchain)
{
	assert(this);
	assert(desc);
	assert(desc->surface);
	assert(swapchain);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_Instance *instance_ptr = device_ptr->instance;

	IDXGIFactory2 *d3d12_factory = instance_ptr->factory;

	// old swapchain
	IDXGISwapChain3 *old_d3d12_swapchain = NULL;

	if (desc->old_swapchain != OPAL_NULL_HANDLE)
	{
		DirectX12_Swapchain *old_swapchain_ptr = (DirectX12_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)desc->old_swapchain);
		assert(old_swapchain_ptr);

		uint32_t mode_mismatch = old_swapchain_ptr->mode != desc->mode;
		uint32_t surface_mismatch = old_swapchain_ptr->surface != desc->surface;
		uint32_t usage_mismatch = old_swapchain_ptr->usage != desc->usage;
		uint32_t queue_mismatch = old_swapchain_ptr->queue != desc->queue;

		old_d3d12_swapchain = old_swapchain_ptr->swapchain;
		old_swapchain_ptr->swapchain = NULL;
		directx12_deviceDestroySwapchain(this, desc->old_swapchain);

		if (mode_mismatch || surface_mismatch || usage_mismatch || queue_mismatch)
		{
			IDXGISwapChain3_Release(old_d3d12_swapchain);
			old_d3d12_swapchain = NULL;
		}
	}

	// surface
	DirectX12_Surface *surface_ptr = (DirectX12_Surface *)opal_poolGetElement(&instance_ptr->surfaces, (Opal_PoolHandle)desc->surface);
	assert(surface_ptr);

	// surface capabilities
	uint32_t num_textures = (desc->mode == OPAL_PRESENT_MODE_IMMEDIATE) ? 2 : 3;

	// present queue
	DirectX12_Queue *queue_ptr = (DirectX12_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)desc->queue);
	assert(queue_ptr);

	// present mode
	UINT flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
	if (desc->mode == OPAL_PRESENT_MODE_IMMEDIATE)
		flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

	// surface format
	DXGI_FORMAT format = directx12_helperToDXGITextureFormat(desc->format.texture_format);
	if (format == DXGI_FORMAT_UNKNOWN)
	{
		if (old_d3d12_swapchain)
			IDXGISwapChain3_Release(old_d3d12_swapchain);

		return OPAL_SWAPCHAIN_FORMAT_NOT_SUPPORTED;
	}

	IDXGISwapChain3 *d3d12_swapchain3 = NULL;
	HRESULT hr = S_OK;

	if (old_d3d12_swapchain)
	{
		hr = IDXGISwapChain3_ResizeBuffers(old_d3d12_swapchain, num_textures, 0, 0, format, flags);
		if (!SUCCEEDED(hr))
		{
			IDXGISwapChain3_Release(old_d3d12_swapchain);
			return directx12_checkResult(device_ptr, hr);
		}

		d3d12_swapchain3 = old_d3d12_swapchain;
	}
	else
	{
		DXGI_SWAP_CHAIN_DESC1 swapchain_info = {0};
		swapchain_info.Format = format;
		swapchain_info.Stereo = FALSE;
		swapchain_info.SampleDesc.Count = 1;
		swapchain_info.SampleDesc.Quality = 0;
		swapchain_info.BufferUsage = directx12_helperToDXGIUsage(desc->usage);
		swapchain_info.BufferCount = num_textures;
		swapchain_info.Scaling = DXGI_SCALING_STRETCH;
		swapchain_info.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		swapchain_info.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
		swapchain_info.Flags = flags;

		IDXGISwapChain1 *d3d12_swapchain1 = NULL;
		hr = IDXGIFactory2_CreateSwapChainForHwnd(d3d12_factory, (IUnknown *)queue_ptr->queue, surface_ptr->handle, &swapchain_info, NULL, NULL, &d3d12_swapchain1);
		if (!SUCCEEDED(hr))
			return directx12_checkResult(device_ptr, hr);

		hr = IDXGISwapChain1_QueryInterface(d3d12_swapchain1, &IID_IDXGISwapChain3, &d3d12_swapchain3);
		IDXGISwapChain1_Release(d3d12_swapchain1);

		if (!SUCCEEDED(hr))
			return directx12_checkResult(device_ptr, hr);
	}

	DXGI_COLOR_SPACE_TYPE color_space = directx12_helperToDXGIColorSpace(desc->format.color_space);
	UINT color_space_support = 0;

	hr = IDXGISwapChain3_CheckColorSpaceSupport(d3d12_swapchain3, color_space, &color_space_support);
	if (!SUCCEEDED(hr))
	{
		IDXGISwapChain3_Release(d3d12_swapchain3);
		return directx12_checkResult(device_ptr, hr);
	}

	if (color_space_support == 0)
	{
		IDXGISwapChain3_Release(d3d12_swapchain3);
		return OPAL_SWAPCHAIN_COLOR_SPACE_NOT_SUPPORTED;
	}

	hr = IDXGISwapChain3_SetColorSpace1(d3d12_swapchain3, color_space);
	if (!SUCCEEDED(hr))
	{
		IDXGISwapChain3_Release(d3d12_swapchain3);
		return directx12_checkResult(device_ptr, hr);
	}

	Opal_Texture *textures = (Opal_Texture *)malloc(sizeof(Opal_Texture) * num_textures);
	memset(textures, OPAL_NULL_HANDLE, sizeof(Opal_Texture) * num_textures);

	Opal_TextureView *texture_views = (Opal_TextureView *)malloc(sizeof(Opal_TextureView) * num_textures);
	memset(texture_views, OPAL_NULL_HANDLE, sizeof(Opal_TextureView) * num_textures);

	BOOL success = TRUE;
	for (uint32_t i = 0; i < num_textures; ++i)
	{
		DirectX12_TextureView result = {0};

		hr = IDXGISwapChain3_GetBuffer(d3d12_swapchain3, i, &IID_ID3D12Resource, &result.texture);
		if (!SUCCEEDED(hr))
		{
			success = FALSE;
			break;
		}

		result.srv_desc.Format = format;
		result.srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		result.srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		result.srv_desc.Texture2D.MipLevels = 1;

		result.uav_desc.Format = format;
		result.uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;

		result.rtv_desc.Format = format;
		result.rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;

		result.dsv_desc.Format = format;
		result.dsv_desc.Flags = D3D12_DSV_FLAG_NONE;
		result.dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;

		result.layer_count = 1;
		result.plane_count = 1;
		result.opal_format = desc->format.texture_format;
		result.swapchain_texture = TRUE;

		texture_views[i] = (Opal_TextureView)opal_poolAddElement(&device_ptr->texture_views, &result);

		ID3D12Resource_AddRef(result.texture);

		DirectX12_Texture texture_result = {0};
		texture_result.texture = result.texture;
		texture_result.format = format;
		texture_result.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		texture_result.mip_count = 1;
		texture_result.layer_count = 1;
		texture_result.plane_count = 1;
		texture_result.samples = 1;
		texture_result.usage = desc->usage;
		texture_result.opal_format = desc->format.texture_format;
		texture_result.swapchain_texture = TRUE;

		textures[i] = (Opal_Texture)opal_poolAddElement(&device_ptr->textures, &texture_result);
	}

	if (success != TRUE)
	{
		for (uint32_t i = 0; i < num_textures; ++i)
		{
			if (texture_views[i] != OPAL_NULL_HANDLE)
			{
				DirectX12_TextureView *texture_view_ptr = (DirectX12_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)texture_views[i]);
				assert(texture_view_ptr);

				directx12_destroyTextureView(device_ptr, texture_view_ptr);
				opal_poolRemoveElement(&device_ptr->texture_views, (Opal_PoolHandle)texture_views[i]);
			}

			if (textures[i] != OPAL_NULL_HANDLE)
			{
				DirectX12_Texture *texture_ptr = (DirectX12_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)textures[i]);
				assert(texture_ptr);

				ID3D12Resource_Release(texture_ptr->texture);
				opal_poolRemoveElement(&device_ptr->textures, (Opal_PoolHandle)textures[i]);
			}
		}

		free(textures);
		free(texture_views);
		IDXGISwapChain3_Release(d3d12_swapchain3);
		return directx12_checkResult(device_ptr, hr);
	}

	// create opal struct
	DirectX12_Swapchain result = {0};
	result.swapchain = d3d12_swapchain3;
	result.textures = textures;
	result.texture_views = texture_views;
	result.current_index = IDXGISwapChain3_GetCurrentBackBufferIndex(d3d12_swapchain3);
	result.num_textures = num_textures;
	result.mode = desc->mode;
	result.usage = desc->usage;
	result.surface = desc->surface;
	result.queue = desc->queue;

	if (desc->mode == OPAL_PRESENT_MODE_IMMEDIATE)
		result.present_flags = DXGI_PRESENT_ALLOW_TEARING;

	*swapchain = (Opal_Swapchain)opal_poolAddElement(&device_ptr->swapchains, &result);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroySemaphore(Opal_Device this, Opal_Semaphore semaphore)
{
	assert(this);
	assert(semaphore);

	Opal_PoolHandle handle = (Opal_PoolHandle)semaphore;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_Semaphore *semaphore_ptr = (DirectX12_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, handle);
	assert(semaphore_ptr);

	opal_poolRemoveElement(&device_ptr->semaphores, handle);

	directx12_destroySemaphore(device_ptr, semaphore_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyFence(Opal_Device this, Opal_Fence fence)
{
	assert(this);
	assert(fence);

	Opal_PoolHandle handle = (Opal_PoolHandle)fence;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_Fence *fence_ptr = (DirectX12_Fence *)opal_poolGetElement(&device_ptr->fences, handle);
	assert(fence_ptr);

	opal_poolRemoveElement(&device_ptr->fences, handle);

	directx12_destroyFence(device_ptr, fence_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyBuffer(Opal_Device this, Opal_Buffer buffer)
{
	assert(this);
	assert(buffer);

	Opal_PoolHandle handle = (Opal_PoolHandle)buffer;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_Buffer *buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, handle);
	assert(buffer_ptr);

	opal_poolRemoveElement(&device_ptr->buffers, handle);

	directx12_destroyBuffer(device_ptr, buffer_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyTexture(Opal_Device this, Opal_Texture texture)
{
	assert(this);
	assert(texture);

	Opal_PoolHandle handle = (Opal_PoolHandle)texture;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_Texture *texture_ptr = (DirectX12_Texture *)opal_poolGetElement(&device_ptr->textures, handle);
	assert(texture_ptr);
	assert(texture_ptr->swapchain_texture == FALSE);

	opal_poolRemoveElement(&device_ptr->textures, handle);

	directx12_destroyTexture(device_ptr, texture_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyTextureView(Opal_Device this, Opal_TextureView texture_view)
{
	assert(this);
	assert(texture_view);

	Opal_PoolHandle handle = (Opal_PoolHandle)texture_view;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_TextureView *texture_view_ptr = (DirectX12_TextureView *)opal_poolGetElement(&device_ptr->texture_views, handle);
	assert(texture_view_ptr);
	assert(texture_view_ptr->swapchain_texture == FALSE);

	opal_poolRemoveElement(&device_ptr->texture_views, handle);

	directx12_destroyTextureView(device_ptr, texture_view_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroySampler(Opal_Device this, Opal_Sampler sampler)
{
	assert(this);
	assert(sampler);

	Opal_PoolHandle handle = (Opal_PoolHandle)sampler;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_Sampler *sampler_ptr = (DirectX12_Sampler *)opal_poolGetElement(&device_ptr->samplers, handle);
	assert(sampler_ptr);

	opal_poolRemoveElement(&device_ptr->samplers, handle);

	directx12_destroySampler(device_ptr, sampler_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyAccelerationStructure(Opal_Device this, Opal_AccelerationStructure acceleration_structure)
{
	assert(this);
	assert(acceleration_structure);

	Opal_PoolHandle handle = (Opal_PoolHandle)acceleration_structure;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_AccelerationStructure *acceleration_structure_ptr = (DirectX12_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, handle);
	assert(acceleration_structure_ptr);

	opal_poolRemoveElement(&device_ptr->acceleration_structures, handle);

	directx12_destroyAccelerationStructure(device_ptr, acceleration_structure_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyShaderBindingTable(Opal_Device this, Opal_ShaderBindingTable shader_binding_table)
{
	assert(this);
	assert(shader_binding_table);

	Opal_PoolHandle handle = (Opal_PoolHandle)shader_binding_table;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_ShaderBindingTable *shader_binding_table_ptr = (DirectX12_ShaderBindingTable *)opal_poolGetElement(&device_ptr->shader_binding_tables, handle);
	assert(shader_binding_table_ptr);

	opal_poolRemoveElement(&device_ptr->shader_binding_tables, handle);

	directx12_destroyShaderBindingTable(device_ptr, shader_binding_table_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyCommandAllocator(Opal_Device this, Opal_CommandAllocator command_allocator)
{
	assert(this);
	assert(command_allocator);

	Opal_PoolHandle handle = (Opal_PoolHandle)command_allocator;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandAllocator *command_allocator_ptr = (DirectX12_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, handle);
	assert(command_allocator_ptr);

	// TODO: fix memory leak caused by orphaned DirectX12_CommandBuffer instances

	opal_poolRemoveElement(&device_ptr->command_allocators, handle);

	directx12_destroyCommandAllocator(device_ptr, command_allocator_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyCommandBuffer(Opal_Device this, Opal_CommandBuffer command_buffer)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);

	// TODO: remove handle from directx12_CommandPool instance

	directx12_destroyCommandBuffer(device_ptr, command_buffer_ptr);

	opal_poolRemoveElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyShader(Opal_Device this, Opal_Shader shader)
{
	assert(this);
	assert(shader);

	Opal_PoolHandle handle = (Opal_PoolHandle)shader;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_Shader *shader_ptr = (DirectX12_Shader *)opal_poolGetElement(&device_ptr->shaders, handle);
	assert(shader_ptr);

	opal_poolRemoveElement(&device_ptr->shaders, handle);

	directx12_destroyShader(device_ptr, shader_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyDescriptorHeap(Opal_Device this, Opal_DescriptorHeap descriptor_heap)
{
	assert(this);
	assert(descriptor_heap);

	Opal_PoolHandle handle = (Opal_PoolHandle)descriptor_heap;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_DescriptorHeap *descriptor_heap_ptr = (DirectX12_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, handle);
	assert(descriptor_heap_ptr);

	opal_poolRemoveElement(&device_ptr->descriptor_heaps, handle);

	directx12_destroyDescriptorHeap(device_ptr, descriptor_heap_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyDescriptorSetLayout(Opal_Device this, Opal_DescriptorSetLayout descriptor_set_layout)
{
	assert(this);
	assert(descriptor_set_layout);

	Opal_PoolHandle handle = (Opal_PoolHandle)descriptor_set_layout;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_DescriptorSetLayout *descriptor_set_layout_ptr = (DirectX12_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, handle);
	assert(descriptor_set_layout_ptr);

	opal_poolRemoveElement(&device_ptr->descriptor_set_layouts, handle);

	directx12_destroyDescriptorSetLayout(device_ptr, descriptor_set_layout_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyPipelineLayout(Opal_Device this, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(pipeline_layout);

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline_layout;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_PipelineLayout *pipeline_layout_ptr = (DirectX12_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, handle);
	assert(pipeline_layout_ptr);

	opal_poolRemoveElement(&device_ptr->pipeline_layouts, handle);

	directx12_destroyPipelineLayout(device_ptr, pipeline_layout_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyGraphicsPipeline(Opal_Device this, Opal_GraphicsPipeline pipeline)
{
	assert(this);
	assert(pipeline);

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_GraphicsPipeline *pipeline_ptr = (DirectX12_GraphicsPipeline *)opal_poolGetElement(&device_ptr->graphics_pipelines, handle);
	assert(pipeline_ptr);

	opal_poolRemoveElement(&device_ptr->graphics_pipelines, handle);

	directx12_destroyGraphicsPipeline(device_ptr, pipeline_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyComputePipeline(Opal_Device this, Opal_ComputePipeline pipeline)
{
	assert(this);
	assert(pipeline);

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_ComputePipeline *pipeline_ptr = (DirectX12_ComputePipeline *)opal_poolGetElement(&device_ptr->compute_pipelines, handle);
	assert(pipeline_ptr);

	opal_poolRemoveElement(&device_ptr->compute_pipelines, handle);

	directx12_destroyComputePipeline(device_ptr, pipeline_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroyRaytracePipeline(Opal_Device this, Opal_RaytracePipeline pipeline)
{
	assert(this);
	assert(pipeline);

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_RaytracePipeline *pipeline_ptr = (DirectX12_RaytracePipeline *)opal_poolGetElement(&device_ptr->raytrace_pipelines, handle);
	assert(pipeline_ptr);

	opal_poolRemoveElement(&device_ptr->raytrace_pipelines, handle);

	directx12_destroyRaytracePipeline(device_ptr, pipeline_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroySwapchain(Opal_Device this, Opal_Swapchain swapchain)
{
	assert(this);
	assert(swapchain);

	Opal_PoolHandle handle = (Opal_PoolHandle)swapchain;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_Swapchain *swapchain_ptr = (DirectX12_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, handle);
	assert(swapchain_ptr);

	opal_poolRemoveElement(&device_ptr->swapchains, handle);

	directx12_destroySwapchain(device_ptr, swapchain_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceDestroy(Opal_Device this)
{
	assert(this);

	DirectX12_Device *ptr = (DirectX12_Device *)this;

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->swapchains);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_Swapchain *swapchain_ptr = (DirectX12_Swapchain *)opal_poolGetElementByIndex(&ptr->swapchains, head);
			directx12_destroySwapchain(ptr, swapchain_ptr);

			head = opal_poolGetNextIndex(&ptr->swapchains, head);
		}

		opal_poolShutdown(&ptr->swapchains);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->raytrace_pipelines);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_RaytracePipeline *pipeline_ptr = (DirectX12_RaytracePipeline *)opal_poolGetElementByIndex(&ptr->raytrace_pipelines, head);
			directx12_destroyRaytracePipeline(ptr, pipeline_ptr);

			head = opal_poolGetNextIndex(&ptr->raytrace_pipelines, head);
		}

		opal_poolShutdown(&ptr->raytrace_pipelines);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->compute_pipelines);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_ComputePipeline *pipeline_ptr = (DirectX12_ComputePipeline *)opal_poolGetElementByIndex(&ptr->compute_pipelines, head);
			directx12_destroyComputePipeline(ptr, pipeline_ptr);

			head = opal_poolGetNextIndex(&ptr->compute_pipelines, head);
		}

		opal_poolShutdown(&ptr->compute_pipelines);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->graphics_pipelines);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_GraphicsPipeline *pipeline_ptr = (DirectX12_GraphicsPipeline *)opal_poolGetElementByIndex(&ptr->graphics_pipelines, head);
			directx12_destroyGraphicsPipeline(ptr, pipeline_ptr);

			head = opal_poolGetNextIndex(&ptr->graphics_pipelines, head);
		}

		opal_poolShutdown(&ptr->graphics_pipelines);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->pipeline_layouts);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_PipelineLayout *pipeline_layout_ptr = (DirectX12_PipelineLayout *)opal_poolGetElementByIndex(&ptr->pipeline_layouts, head);
			directx12_destroyPipelineLayout(ptr, pipeline_layout_ptr);

			head = opal_poolGetNextIndex(&ptr->pipeline_layouts, head);
		}

		opal_poolShutdown(&ptr->pipeline_layouts);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->descriptor_sets);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_DescriptorSet *descriptor_set_ptr = (DirectX12_DescriptorSet *)opal_poolGetElementByIndex(&ptr->descriptor_sets, head);
			directx12_destroyDescriptorSet(ptr, descriptor_set_ptr);

			head = opal_poolGetNextIndex(&ptr->descriptor_sets, head);
		}

		opal_poolShutdown(&ptr->descriptor_sets);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->descriptor_set_layouts);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_DescriptorSetLayout *descriptor_set_layout_ptr = (DirectX12_DescriptorSetLayout *)opal_poolGetElementByIndex(&ptr->descriptor_set_layouts, head);
			directx12_destroyDescriptorSetLayout(ptr, descriptor_set_layout_ptr);

			head = opal_poolGetNextIndex(&ptr->descriptor_set_layouts, head);
		}

		opal_poolShutdown(&ptr->descriptor_set_layouts);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->descriptor_heaps);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_DescriptorHeap *descriptor_heap_ptr = (DirectX12_DescriptorHeap *)opal_poolGetElementByIndex(&ptr->descriptor_heaps, head);
			directx12_destroyDescriptorHeap(ptr, descriptor_heap_ptr);

			head = opal_poolGetNextIndex(&ptr->descriptor_heaps, head);
		}

		opal_poolShutdown(&ptr->descriptor_heaps);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->shaders);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_Shader *shader_ptr = (DirectX12_Shader *)opal_poolGetElementByIndex(&ptr->shaders, head);
			directx12_destroyShader(ptr, shader_ptr);

			head = opal_poolGetNextIndex(&ptr->shaders, head);
		}

		opal_poolShutdown(&ptr->shaders);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->command_buffers);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElementByIndex(&ptr->command_buffers, head);
			directx12_destroyCommandBuffer(ptr, command_buffer_ptr);

			head = opal_poolGetNextIndex(&ptr->command_buffers, head);
		}

		opal_poolShutdown(&ptr->command_buffers);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->command_allocators);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_CommandAllocator *command_allocator_ptr = (DirectX12_CommandAllocator *)opal_poolGetElementByIndex(&ptr->command_allocators, head);
			directx12_destroyCommandAllocator(ptr, command_allocator_ptr);

			head = opal_poolGetNextIndex(&ptr->command_allocators, head);
		}

		opal_poolShutdown(&ptr->command_allocators);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->shader_binding_tables);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_ShaderBindingTable *shader_binding_table_ptr = (DirectX12_ShaderBindingTable *)opal_poolGetElementByIndex(&ptr->shader_binding_tables, head);
			directx12_destroyShaderBindingTable(ptr, shader_binding_table_ptr);

			head = opal_poolGetNextIndex(&ptr->shader_binding_tables, head);
		}

		opal_poolShutdown(&ptr->shader_binding_tables);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->acceleration_structures);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_AccelerationStructure *acceleration_structure_ptr = (DirectX12_AccelerationStructure *)opal_poolGetElementByIndex(&ptr->acceleration_structures, head);
			directx12_destroyAccelerationStructure(ptr, acceleration_structure_ptr);

			head = opal_poolGetNextIndex(&ptr->acceleration_structures, head);
		}

		opal_poolShutdown(&ptr->acceleration_structures);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->samplers);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_Sampler *sampler_ptr = (DirectX12_Sampler *)opal_poolGetElementByIndex(&ptr->samplers, head);
			directx12_destroySampler(ptr, sampler_ptr);

			head = opal_poolGetNextIndex(&ptr->samplers, head);
		}

		opal_poolShutdown(&ptr->samplers);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->texture_views);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_TextureView *texture_view_ptr = (DirectX12_TextureView *)opal_poolGetElementByIndex(&ptr->texture_views, head);
			directx12_destroyTextureView(ptr, texture_view_ptr);

			head = opal_poolGetNextIndex(&ptr->texture_views, head);
		}

		opal_poolShutdown(&ptr->texture_views);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->textures);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_Texture *texture_ptr = (DirectX12_Texture *)opal_poolGetElementByIndex(&ptr->textures, head);
			directx12_destroyTexture(ptr, texture_ptr);

			head = opal_poolGetNextIndex(&ptr->textures, head);
		}

		opal_poolShutdown(&ptr->textures);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->buffers);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_Buffer *buffer_ptr = (DirectX12_Buffer *)opal_poolGetElementByIndex(&ptr->buffers, head);
			directx12_destroyBuffer(ptr, buffer_ptr);

			head = opal_poolGetNextIndex(&ptr->buffers, head);
		}

		opal_poolShutdown(&ptr->buffers);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->fences);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_Fence *fence_ptr = (DirectX12_Fence *)opal_poolGetElementByIndex(&ptr->fences, head);
			directx12_destroyFence(ptr, fence_ptr);

			head = opal_poolGetNextIndex(&ptr->fences, head);
		}

		opal_poolShutdown(&ptr->fences);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->semaphores);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_Semaphore *semaphore_ptr = (DirectX12_Semaphore *)opal_poolGetElementByIndex(&ptr->semaphores, head);
			directx12_destroySemaphore(ptr, semaphore_ptr);

			head = opal_poolGetNextIndex(&ptr->semaphores, head);
		}

		opal_poolShutdown(&ptr->semaphores);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->queues);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			DirectX12_Queue *queue_ptr = (DirectX12_Queue *)opal_poolGetElementByIndex(&ptr->queues, head);
			directx12_destroyQueue(ptr, queue_ptr);

			head = opal_poolGetNextIndex(&ptr->queues, head);
		}

		opal_poolShutdown(&ptr->queues);
	}

	for (uint32_t i = 0; i < OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX; ++i)
		free(ptr->queue_handles[i]);

	opal_bumpShutdown(&ptr->bump);

	directx12_destroyFramebufferDescriptorHeap(ptr, &ptr->framebuffer_descriptor_heap);

	Opal_Result result = directx12_allocatorShutdown(ptr);
	assert(result == OPAL_SUCCESS);

	OPAL_UNUSED(result);

	directx12_flushDebugMessages(ptr);

	if (ptr->info_queue1)
	{
		ID3D12InfoQueue1_UnregisterMessageCallback(ptr->info_queue1, ptr->info_queue1_cookie);
		ID3D12InfoQueue1_Release(ptr->info_queue1);
	}

	if (ptr->info_queue)
	{
		ID3D12InfoQueue_Release(ptr->info_queue);
	}

	IDXGIAdapter1_Release(ptr->adapter);
	ID3D12Device_Release(ptr->device);

	free(ptr);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceBuildShaderBindingTable(Opal_Device this, Opal_ShaderBindingTable shader_binding_table, const Opal_ShaderBindingTableBuildDesc *desc)
{
	assert(this);
	assert(desc);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;
	
	uint32_t handle_size = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
	uint32_t handle_alignment = D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT;
	uint32_t base_alignment = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
	
	uint32_t aligned_handle_size = alignUp(handle_size, handle_alignment);

	DirectX12_ShaderBindingTable *shader_binding_table_ptr = (DirectX12_ShaderBindingTable *)opal_poolGetElement(&device_ptr->shader_binding_tables, (Opal_PoolHandle)shader_binding_table);
	assert(shader_binding_table_ptr);

	DirectX12_RaytracePipeline *pipeline_ptr = (DirectX12_RaytracePipeline *)opal_poolGetElement(&device_ptr->raytrace_pipelines, (Opal_PoolHandle)shader_binding_table_ptr->pipeline);
	assert(pipeline_ptr);

	uint32_t sbt_raygen_size = alignUp(desc->num_raygen_indices * aligned_handle_size, base_alignment);
	uint32_t sbt_miss_size = alignUp(desc->num_miss_indices * aligned_handle_size, base_alignment);
	uint32_t sbt_intersection_size = alignUp(desc->num_intersection_indices * aligned_handle_size, base_alignment);
	
	uint64_t sbt_buffer_size = sbt_raygen_size + sbt_intersection_size + sbt_miss_size;
	
	if (shader_binding_table_ptr->buffer_size < sbt_buffer_size)
	{
		if (shader_binding_table_ptr->buffer != NULL)
		{
			ID3D12Resource_Unmap(shader_binding_table_ptr->buffer, 0, NULL);
			ID3D12Resource_Release(shader_binding_table_ptr->buffer);
			directx12_allocatorFreeMemory(device_ptr, shader_binding_table_ptr->allocation);

			shader_binding_table_ptr->buffer = NULL;
			shader_binding_table_ptr->buffer_ptr = NULL;
		}

		D3D12_RESOURCE_DESC buffer_info = {0};
		buffer_info.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		buffer_info.Alignment = 0;
		buffer_info.Width = sbt_buffer_size;
		buffer_info.Height = 1;
		buffer_info.DepthOrArraySize = 1;
		buffer_info.MipLevels = 1;
		buffer_info.Format = DXGI_FORMAT_UNKNOWN;
		buffer_info.SampleDesc.Count = 1;
		buffer_info.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

		D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_GENERIC_READ;
		Opal_Result result = directx12_createBuffer(device_ptr, &buffer_info, initial_state, OPAL_ALLOCATION_MEMORY_TYPE_UPLOAD, OPAL_ALLOCATION_HINT_AUTO, &shader_binding_table_ptr->buffer, &shader_binding_table_ptr->allocation);
		if (result != OPAL_SUCCESS)
			return result;

		HRESULT hr = ID3D12Resource_Map(shader_binding_table_ptr->buffer, 0, NULL, &shader_binding_table_ptr->buffer_ptr);
		if (!SUCCEEDED(hr))
		{
			ID3D12Resource_Release(shader_binding_table_ptr->buffer);
			directx12_allocatorFreeMemory(device_ptr, shader_binding_table_ptr->allocation);

			shader_binding_table_ptr->buffer = NULL;
			return directx12_checkResult(device_ptr, hr);
		}

		shader_binding_table_ptr->address = ID3D12Resource_GetGPUVirtualAddress(shader_binding_table_ptr->buffer);
		shader_binding_table_ptr->buffer_size = sbt_buffer_size;
	}

	const uint8_t *src_raygen_handles = pipeline_ptr->shader_handles;
	const uint8_t *src_miss_handles = src_raygen_handles + pipeline_ptr->num_raygen_handles * handle_size;
	const uint8_t *src_intersection_handles = src_miss_handles + pipeline_ptr->num_miss_handles * handle_size;

	uint8_t *dst_raygen_handles = shader_binding_table_ptr->buffer_ptr;
	uint8_t *dst_miss_handles = dst_raygen_handles + sbt_raygen_size;
	uint8_t *dst_intersection_handles = dst_miss_handles + sbt_miss_size;

	for (uint32_t i = 0; i < desc->num_raygen_indices; ++i)
	{
		assert(desc->raygen_indices[i] < pipeline_ptr->num_raygen_handles);

		uint32_t offset = desc->raygen_indices[i] * handle_size;
		memcpy(dst_raygen_handles, src_raygen_handles + offset, handle_size);
		dst_raygen_handles += aligned_handle_size;
	}

	for (uint32_t i = 0; i < desc->num_miss_indices; ++i)
	{
		assert(desc->miss_indices[i] < pipeline_ptr->num_miss_handles);

		uint32_t offset = desc->miss_indices[i] * handle_size;
		memcpy(dst_miss_handles, src_miss_handles + offset, handle_size);
		dst_miss_handles += aligned_handle_size;
	}

	for (uint32_t i = 0; i < desc->num_intersection_indices; ++i)
	{
		assert(desc->intersection_indices[i] < pipeline_ptr->num_intersection_handles);

		uint32_t offset = desc->intersection_indices[i] * handle_size;
		memcpy(dst_intersection_handles, src_intersection_handles + offset, handle_size);
		dst_intersection_handles += aligned_handle_size;
	}

	shader_binding_table_ptr->num_raygen_handles = desc->num_raygen_indices;
	shader_binding_table_ptr->num_miss_handles = desc->num_miss_indices;
	shader_binding_table_ptr->num_intersection_handles = desc->num_intersection_indices;
	
	shader_binding_table_ptr->raygen_entry = 0;
	shader_binding_table_ptr->miss_entry = 0;
	shader_binding_table_ptr->intersection_entry = 0;

	if (desc->num_raygen_indices > 0)
		shader_binding_table_ptr->raygen_entry = shader_binding_table_ptr->address;

	if (desc->num_miss_indices > 0)
		shader_binding_table_ptr->miss_entry = shader_binding_table_ptr->address + sbt_raygen_size;

	if (desc->num_intersection_indices > 0)
		shader_binding_table_ptr->intersection_entry = shader_binding_table_ptr->address + sbt_raygen_size + sbt_miss_size;

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceBuildAccelerationStructureInstanceBuffer(Opal_Device this, const Opal_AccelerationStructureInstanceBufferBuildDesc *desc)
{
	assert(this);
	assert(desc);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	void *ptr = NULL;
	Opal_Result result = directx12_deviceMapBuffer(this, desc->buffer.buffer, &ptr);
	if (result != OPAL_SUCCESS)
		return result;

	uint8_t *dst_data = (uint8_t *)ptr + desc->buffer.offset;

	for (uint32_t i = 0; i < desc->num_instances; ++i)
	{
		const Opal_AccelerationStructureInstance *opal_instance = &desc->instances[i];
		D3D12_RAYTRACING_INSTANCE_DESC *d3d12_instance = (D3D12_RAYTRACING_INSTANCE_DESC *)dst_data;

		DirectX12_AccelerationStructure *blas_ptr = (DirectX12_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)opal_instance->blas);
		assert(blas_ptr);

		memcpy(&d3d12_instance->Transform, opal_instance->transform, sizeof(FLOAT) * 12);
		d3d12_instance->InstanceID = opal_instance->custom_index;
		d3d12_instance->InstanceMask = opal_instance->mask;
		d3d12_instance->InstanceContributionToHitGroupIndex = opal_instance->intersection_index_offset;
		d3d12_instance->Flags = directx12_helperToAccelerationStructureInstanceFlags(opal_instance->flags);
		d3d12_instance->AccelerationStructure = blas_ptr->address;

		dst_data += sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
	}

	return directx12_deviceUnmapBuffer(this, desc->buffer.buffer);
}

static Opal_Result directx12_deviceResetCommandAllocator(Opal_Device this, Opal_CommandAllocator command_allocator)
{
	assert(this);
	assert(command_allocator);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_CommandAllocator *command_allocator_ptr = (DirectX12_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, (Opal_PoolHandle)command_allocator);
	assert(command_allocator_ptr);

	HRESULT hr = ID3D12CommandAllocator_Reset(command_allocator_ptr->allocator);
	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	// FIXME: reset all related command allocators

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceAllocateDescriptorSet(Opal_Device this, const Opal_DescriptorSetAllocationDesc *desc, Opal_DescriptorSet *descriptor_set)
{
	assert(this);
	assert(desc);
	assert(descriptor_set);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_DescriptorSetLayout *descriptor_set_layout_ptr = (DirectX12_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)desc->layout);
	assert(descriptor_set_layout_ptr);

	uint32_t num_resource_descriptors = 0;
	num_resource_descriptors += descriptor_set_layout_ptr->num_cbv_descriptors;
	num_resource_descriptors += descriptor_set_layout_ptr->num_srv_descriptors;
	num_resource_descriptors += descriptor_set_layout_ptr->num_uav_descriptors;

	uint32_t num_sampler_descriptors = descriptor_set_layout_ptr->num_sampler_descriptors;

	DirectX12_DescriptorSet result = {0};

	uint32_t dynamic = (descriptor_set_layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0;
	if (dynamic)
	{
		assert(num_sampler_descriptors == 0);
		assert(desc->num_entries <= num_resource_descriptors);

		result.dynamic_entries = (Opal_DescriptorSetEntry *)malloc(sizeof(Opal_DescriptorSetEntry) * num_resource_descriptors);
		memset(result.dynamic_entries, 0, sizeof(Opal_DescriptorSetEntry) * num_resource_descriptors);

		num_resource_descriptors = 0;
	}

	DirectX12_DescriptorHeap *heap_ptr = NULL;
	if (num_resource_descriptors > 0 || num_sampler_descriptors > 0)
	{
		heap_ptr = (DirectX12_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)desc->heap);
		assert(heap_ptr);
	}

	if (num_resource_descriptors > 0)
	{
		Opal_Result opal_result = opal_heapAlloc(&heap_ptr->resource_heap, num_resource_descriptors, &result.resource_allocation);
		if (opal_result != OPAL_SUCCESS)
			return opal_result;

		UINT stride = ID3D12Device_GetDescriptorHandleIncrementSize(device_ptr->device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

		ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heap_ptr->resource_memory, &result.resource_handle);
		result.resource_handle.ptr += stride * result.resource_allocation.offset;
	}

	if (num_sampler_descriptors > 0)
	{
		Opal_Result opal_result = opal_heapAlloc(&heap_ptr->sampler_heap, num_sampler_descriptors, &result.sampler_allocation);
		if (opal_result != OPAL_SUCCESS)
			return opal_result;

		UINT stride = ID3D12Device_GetDescriptorHandleIncrementSize(device_ptr->device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

		ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heap_ptr->sampler_memory, &result.sampler_handle);
		result.sampler_handle.ptr += stride * result.sampler_allocation.offset;
	}

	result.layout = desc->layout;
	result.heap = desc->heap;

	*descriptor_set = (Opal_DescriptorSet)opal_poolAddElement(&device_ptr->descriptor_sets, &result);

	if (desc->num_entries == 0)
		return OPAL_SUCCESS;

	assert(desc->entries);

	Opal_Result opal_result = directx12_deviceUpdateDescriptorSet(this, *descriptor_set, desc->num_entries, desc->entries);
	if (opal_result != OPAL_SUCCESS)
	{
		directx12_deviceFreeDescriptorSet(this, *descriptor_set);
		*descriptor_set = OPAL_NULL_HANDLE;
	}

	return opal_result;
}

static Opal_Result directx12_deviceFreeDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(descriptor_set);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_DescriptorSet *descriptor_set_ptr = (DirectX12_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	directx12_destroyDescriptorSet(device_ptr, descriptor_set_ptr);

	opal_poolRemoveElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceMapBuffer(Opal_Device this, Opal_Buffer buffer, void **ptr)
{
	assert(this);
	assert(buffer);
	assert(ptr);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_Buffer *buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer);
	assert(buffer_ptr);

	HRESULT hr = ID3D12Resource_Map(buffer_ptr->buffer, 0, NULL, ptr);
	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceUnmapBuffer(Opal_Device this, Opal_Buffer buffer)
{
	assert(this);
	assert(buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_Buffer *buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer);
	assert(buffer_ptr);

	ID3D12Resource_Unmap(buffer_ptr->buffer, 0, NULL);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceWriteBuffer(Opal_Device this, Opal_Buffer buffer, uint64_t offset, const void *data, uint64_t size)
{
	assert(this);
	assert(buffer);
	assert(data);
	assert(size > 0);

	uint8_t *ptr = NULL;
	Opal_Result result = directx12_deviceMapBuffer(this, buffer, &ptr);
	if (result != OPAL_SUCCESS)
		return result;

	memcpy(ptr + offset, data, size);

	return directx12_deviceUnmapBuffer(this, buffer);
}

static Opal_Result directx12_deviceUpdateDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set, uint32_t num_entries, const Opal_DescriptorSetEntry *entries)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(descriptor_set);
	OPAL_UNUSED(num_entries);
	OPAL_UNUSED(entries);

	assert(this);
	assert(descriptor_set);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_DescriptorSet *descriptor_set_ptr = (DirectX12_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	DirectX12_DescriptorSetLayout *descriptor_set_layout_ptr = (DirectX12_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)descriptor_set_ptr->layout);
	assert(descriptor_set_layout_ptr);

	uint32_t num_descriptors = 0;
	num_descriptors += descriptor_set_layout_ptr->num_cbv_descriptors;
	num_descriptors += descriptor_set_layout_ptr->num_srv_descriptors;
	num_descriptors += descriptor_set_layout_ptr->num_uav_descriptors;

	uint32_t table_sampler_offset = num_descriptors;
	num_descriptors += descriptor_set_layout_ptr->num_sampler_descriptors;

	typedef struct DescriptorIndices_t
	{
		uint32_t layout;
		uint32_t entry;
	} DescriptorIndices;

	opal_bumpReset(&device_ptr->bump);
	uint32_t resources_ptr_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(DescriptorIndices) * num_entries);
	uint32_t samplers_ptr_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(DescriptorIndices) * num_entries);

	uint32_t num_resources = 0;
	uint32_t num_samplers = 0;
	DescriptorIndices *layout_resource_indices = (DescriptorIndices *)(device_ptr->bump.data + resources_ptr_offset);
	DescriptorIndices *layout_sampler_indices = (DescriptorIndices *)(device_ptr->bump.data + samplers_ptr_offset);

	// TODO: replace naive O(N) layout <-> binding search loop by O(1) hashmap lookup
	for (uint32_t i = 0; i < num_entries; ++i)
	{
		const Opal_DescriptorSetEntry *entry = &entries[i];

		uint32_t index = UINT32_MAX;
		for (uint32_t j = 0; j < num_descriptors; ++j)
		{
			const DirectX12_DescriptorInfo *info = &descriptor_set_layout_ptr->descriptors[j];
			if (info->binding == entry->binding)
			{
				index = j;
				break;
			}
		}

		assert(index != UINT32_MAX);
		if (index < table_sampler_offset)
		{
			layout_resource_indices[num_resources].entry = i;
			layout_resource_indices[num_resources].layout = index;
			num_resources++;
		}
		else
		{
			layout_sampler_indices[num_samplers].entry = i;
			layout_sampler_indices[num_samplers].layout = index;
			num_samplers++;
		}
	}

	uint32_t dynamic = (descriptor_set_layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0;

	if (dynamic)
	{
		assert(num_samplers == 0);

		for (uint32_t i = 0; i < num_resources; ++i)
		{
			uint32_t layout_index = layout_resource_indices[i].layout;
			uint32_t entry_index = layout_resource_indices[i].entry;

			Opal_DescriptorSetEntry *dst_entry = &descriptor_set_ptr->dynamic_entries[layout_index];
			const Opal_DescriptorSetEntry *src_entry = &entries[entry_index];

			memcpy(dst_entry, src_entry, sizeof(Opal_DescriptorSetEntry));
		}

		return OPAL_SUCCESS;
	}

	DirectX12_DescriptorHeap *descriptor_heap_ptr = (DirectX12_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)descriptor_set_ptr->heap);
	assert(descriptor_heap_ptr);

	if (num_resources > 0)
	{
		UINT offset = descriptor_set_ptr->resource_allocation.offset;
		UINT stride = ID3D12Device_GetDescriptorHandleIncrementSize(device_ptr->device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

		D3D12_CPU_DESCRIPTOR_HANDLE dst_start = {0};
		ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(descriptor_heap_ptr->resource_memory, &dst_start);
		dst_start.ptr += stride * offset;

		for (uint32_t i = 0; i < num_resources; ++i)
		{
			uint32_t layout_index = layout_resource_indices[i].layout;
			uint32_t entry_index = layout_resource_indices[i].entry;

			const DirectX12_DescriptorInfo *info = &descriptor_set_layout_ptr->descriptors[layout_index];
			const Opal_DescriptorSetEntry *entry = &entries[entry_index];
			assert(info->binding == entry->binding);
			
			D3D12_CPU_DESCRIPTOR_HANDLE dst_handle = {0};
			dst_handle.ptr = dst_start.ptr + stride * layout_index;

			switch (info->opal_type)
			{
				case OPAL_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
				{
					Opal_BufferView buffer_view = entry->data.buffer_view;
					DirectX12_Buffer *buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer_view.buffer);
					assert(buffer_ptr);

					D3D12_CONSTANT_BUFFER_VIEW_DESC desc = {0};
					desc.BufferLocation = buffer_ptr->address + buffer_view.offset;
					desc.SizeInBytes = (UINT)buffer_view.size;

					ID3D12Device_CreateConstantBufferView(device_ptr->device, &desc, dst_handle);
				}
				break;

				case OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER_READONLY:
				{
					Opal_StorageBufferView buffer_view = entry->data.storage_buffer_view;
					DirectX12_Buffer *buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer_view.buffer);
					assert(buffer_ptr);

					D3D12_SHADER_RESOURCE_VIEW_DESC desc = {0};
					desc.Format = DXGI_FORMAT_UNKNOWN;
					desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
					desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					desc.Buffer.FirstElement = buffer_view.offset / buffer_view.element_size;
					desc.Buffer.NumElements = buffer_view.num_elements;
					desc.Buffer.StructureByteStride = buffer_view.element_size;
					desc.Buffer.Flags = 0;

					ID3D12Device_CreateShaderResourceView(device_ptr->device, buffer_ptr->buffer, &desc, dst_handle);
				}
				break;

				case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_1D:
				case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_2D:
				case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_2D_ARRAY:
				case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_CUBE:
				case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_CUBE_ARRAY:
				case OPAL_DESCRIPTOR_TYPE_SAMPLED_TEXTURE_3D:
				case OPAL_DESCRIPTOR_TYPE_MULTISAMPLED_TEXTURE_2D:
				{
					DirectX12_TextureView *texture_view_ptr = (DirectX12_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)entry->data.texture_view);
					assert(texture_view_ptr);
					assert(texture_view_ptr->plane_count == 1);
					assert(texture_view_ptr->srv_desc.ViewDimension != D3D12_SRV_DIMENSION_UNKNOWN);

					ID3D12Device_CreateShaderResourceView(device_ptr->device, texture_view_ptr->texture, &texture_view_ptr->srv_desc, dst_handle);
				}
				break;

				case OPAL_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE:
				{
					DirectX12_AccelerationStructure *acceleration_structure_ptr = (DirectX12_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)entry->data.acceleration_structure);
					assert(acceleration_structure_ptr);

					D3D12_SHADER_RESOURCE_VIEW_DESC desc = {0};
					desc.Format = DXGI_FORMAT_UNKNOWN;
					desc.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
					desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					desc.RaytracingAccelerationStructure.Location = acceleration_structure_ptr->address;

					ID3D12Device_CreateShaderResourceView(device_ptr->device, NULL, &desc, dst_handle);
				}
				break;

				case OPAL_DESCRIPTOR_TYPE_STORAGE_BUFFER:
				{
					Opal_StorageBufferView buffer_view = entry->data.storage_buffer_view;
					DirectX12_Buffer *buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer_view.buffer);
					assert(buffer_ptr);

					D3D12_UNORDERED_ACCESS_VIEW_DESC desc = {0};
					desc.Format = DXGI_FORMAT_UNKNOWN;
					desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
					desc.Buffer.FirstElement = buffer_view.offset / buffer_view.element_size;
					desc.Buffer.NumElements = buffer_view.num_elements;
					desc.Buffer.StructureByteStride = buffer_view.element_size;
					desc.Buffer.CounterOffsetInBytes = 0;
					desc.Buffer.Flags = 0;

					ID3D12Device_CreateUnorderedAccessView(device_ptr->device, buffer_ptr->buffer, NULL, &desc, dst_handle);
				}
				break;

				case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_1D:
				case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_2D:
				case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_2D_ARRAY:
				case OPAL_DESCRIPTOR_TYPE_STORAGE_TEXTURE_3D:
				{
					DirectX12_TextureView *texture_view_ptr = (DirectX12_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)entry->data.texture_view);
					assert(texture_view_ptr);
					assert(texture_view_ptr->plane_count == 1);
					assert(texture_view_ptr->uav_desc.ViewDimension != D3D12_UAV_DIMENSION_UNKNOWN);

					ID3D12Device_CreateUnorderedAccessView(device_ptr->device, texture_view_ptr->texture, NULL, &texture_view_ptr->uav_desc, dst_handle);
				}
				break;

				default: assert(0); break;
			}
		}
	}

	if (num_samplers > 0)
	{
		UINT offset = descriptor_set_ptr->sampler_allocation.offset;
		UINT stride = ID3D12Device_GetDescriptorHandleIncrementSize(device_ptr->device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

		D3D12_CPU_DESCRIPTOR_HANDLE dst_start = {0};
		ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(descriptor_heap_ptr->sampler_memory, &dst_start);
		dst_start.ptr += stride * offset;

		for (uint32_t i = 0; i < num_samplers; ++i)
		{
			uint32_t layout_index = layout_sampler_indices[i].layout;
			uint32_t entry_index = layout_sampler_indices[i].entry;

			assert(layout_index >= table_sampler_offset);

			const DirectX12_DescriptorInfo *info = &descriptor_set_layout_ptr->descriptors[layout_index];
			const Opal_DescriptorSetEntry *entry = &entries[entry_index];
			assert(info->binding == entry->binding);
			assert(info->opal_type == OPAL_DESCRIPTOR_TYPE_SAMPLER || info->opal_type == OPAL_DESCRIPTOR_TYPE_COMPARE_SAMPLER);
			
			D3D12_CPU_DESCRIPTOR_HANDLE dst_handle = {0};
			dst_handle.ptr = dst_start.ptr + stride * (layout_index - table_sampler_offset);

			Opal_Sampler sampler = entry->data.sampler;
			DirectX12_Sampler *sampler_ptr = (DirectX12_Sampler *)opal_poolGetElement(&device_ptr->samplers, (Opal_PoolHandle)sampler);
			assert(sampler_ptr);

			ID3D12Device_CreateSampler(device_ptr->device, &sampler_ptr->desc, dst_handle);
		}
	}

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceBeginCommandBuffer(Opal_Device this, Opal_CommandBuffer command_buffer)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);

	DirectX12_CommandAllocator *command_allocator_ptr = (DirectX12_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, (Opal_PoolHandle)command_buffer_ptr->allocator);
	assert(command_allocator_ptr);

	if (command_buffer_ptr->recording)
		return OPAL_SUCCESS;

	HRESULT hr = ID3D12GraphicsCommandList6_Reset(command_buffer_ptr->list, command_allocator_ptr->allocator, NULL);
	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	command_buffer_ptr->recording = 1;
	command_buffer_ptr->pipeline_layout = OPAL_NULL_HANDLE;
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceEndCommandBuffer(Opal_Device this, Opal_CommandBuffer command_buffer)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);

	if (command_buffer_ptr->recording == 0)
		return OPAL_SUCCESS;

	HRESULT hr = ID3D12GraphicsCommandList6_Close(command_buffer_ptr->list);
	if (!SUCCEEDED(hr))
		return directx12_checkResult(device_ptr, hr);

	command_buffer_ptr->recording = 0;
	command_buffer_ptr->pipeline_layout = OPAL_NULL_HANDLE;
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceQuerySemaphore(Opal_Device this, Opal_Semaphore semaphore, uint64_t *value)
{
	assert(this);
	assert(semaphore);
	assert(value);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_Semaphore *semaphore_ptr = (DirectX12_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)semaphore);
	assert(semaphore_ptr);

	uint64_t completed = ID3D12Fence_GetCompletedValue(semaphore_ptr->fence);
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	*value = completed;
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceSignalSemaphore(Opal_Device this, Opal_Semaphore semaphore, uint64_t value)
{
	assert(this);
	assert(semaphore);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_Semaphore *semaphore_ptr = (DirectX12_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)semaphore);
	assert(semaphore_ptr);

	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	HRESULT hr = ID3D12Fence_Signal(semaphore_ptr->fence, value);
	if (FAILED(hr))
		return directx12_checkResult(device_ptr, hr);

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceWaitSemaphore(Opal_Device this, Opal_Semaphore semaphore, uint64_t value, uint64_t timeout_milliseconds)
{
	assert(this);
	assert(semaphore);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_Semaphore *semaphore_ptr = (DirectX12_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)semaphore);
	assert(semaphore_ptr);

	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	if (value == 0)
		return OPAL_SUCCESS;

	HRESULT hr = ID3D12Fence_SetEventOnCompletion(semaphore_ptr->fence, value, semaphore_ptr->event);
	if (FAILED(hr))
		return directx12_checkResult(device_ptr, hr);

	DWORD wait = WaitForSingleObjectEx(semaphore_ptr->event, (DWORD)timeout_milliseconds, FALSE);
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	if (wait == WAIT_TIMEOUT)
		return OPAL_WAIT_TIMEOUT;

	if (wait == WAIT_FAILED)
		return OPAL_DIRECTX12_ERROR;

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceWaitQueue(Opal_Device this, Opal_Queue queue)
{
	assert(this);
	assert(queue);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_Queue *queue_ptr = (DirectX12_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)queue);
	assert(queue_ptr);

	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	UINT64 value = queue_ptr->wanted_value + 1;
	HRESULT hr = ID3D12CommandQueue_Signal(queue_ptr->queue, queue_ptr->fence, value);
	if (FAILED(hr))
		return directx12_checkResult(device_ptr, hr);

	queue_ptr->wanted_value = value;

	hr = ID3D12Fence_SetEventOnCompletion(queue_ptr->fence, value, queue_ptr->event);
	if (FAILED(hr))
		return directx12_checkResult(device_ptr, hr);

	DWORD wait = WaitForSingleObjectEx(queue_ptr->event, INFINITE, FALSE);
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	if (wait == WAIT_FAILED)
		return OPAL_DIRECTX12_ERROR;

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceWaitIdle(Opal_Device this)
{
	assert(this);
	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	for (uint32_t i = 0; i < OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX; ++i)
	{
		uint32_t queue_count = device_ptr->device_engines_info.queue_counts[i];
		const Opal_Queue *queues = device_ptr->queue_handles[i];

		for (uint32_t j = 0; j < queue_count; ++j)
		{
			Opal_Result result = directx12_deviceWaitQueue(this, queues[j]);
			if (result != OPAL_SUCCESS)
				return result;
		}
	}

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceSubmit(Opal_Device this, Opal_Queue queue, const Opal_SubmitDesc *desc)
{
	assert(this);
	assert(queue);
	assert(desc);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_Queue *queue_ptr = (DirectX12_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)queue);
	assert(queue_ptr);

	// NOTE: it seems that IDXGISwapChain is internally synchronized,
	//       so no need to emulate it via waiting or signaling fences

	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	for (uint32_t i = 0; i < desc->num_wait_semaphores; ++i)
	{
		DirectX12_Semaphore *semaphore_ptr = (DirectX12_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)desc->wait_semaphores[i]);
		assert(semaphore_ptr);

		HRESULT hr = ID3D12CommandQueue_Wait(queue_ptr->queue, semaphore_ptr->fence, desc->wait_values[i]);
		if (FAILED(hr))
			return directx12_checkResult(device_ptr, hr);
	}

	if (desc->num_command_buffers > 0)
	{
		opal_bumpReset(&device_ptr->bump);
		opal_bumpAlloc(&device_ptr->bump, sizeof(ID3D12CommandList *) * desc->num_command_buffers);
		ID3D12CommandList **submit_command_buffers = (ID3D12CommandList **)(device_ptr->bump.data);

		for (uint32_t i = 0; i < desc->num_command_buffers; ++i)
		{
			DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)desc->command_buffers[i]);
			assert(command_buffer_ptr);

			submit_command_buffers[i] = (ID3D12CommandList *)command_buffer_ptr->list;
		}

		ID3D12CommandQueue_ExecuteCommandLists(queue_ptr->queue, desc->num_command_buffers, submit_command_buffers);
	}

	for (uint32_t i = 0; i < desc->num_signal_semaphores; ++i)
	{
		DirectX12_Semaphore *semaphore_ptr = (DirectX12_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)desc->signal_semaphores[i]);
		assert(semaphore_ptr);

		HRESULT hr = ID3D12CommandQueue_Signal(queue_ptr->queue, semaphore_ptr->fence, desc->signal_values[i]);
		if (FAILED(hr))
			return directx12_checkResult(device_ptr, hr);
	}

	directx12_flushDebugMessages(device_ptr);
	return directx12_checkResult(device_ptr, S_OK);
}

static Opal_Result directx12_deviceAcquire(Opal_Device this, Opal_Swapchain swapchain, Opal_Texture *texture, Opal_TextureView *texture_view)
{
	assert(this);
	assert(swapchain);
	assert(texture);
	assert(texture_view);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_Swapchain *swapchain_ptr = (DirectX12_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)swapchain);
	assert(swapchain_ptr);
	assert(swapchain_ptr->current_index < swapchain_ptr->num_textures);

	*texture = swapchain_ptr->textures[swapchain_ptr->current_index];
	*texture_view = swapchain_ptr->texture_views[swapchain_ptr->current_index];
	return OPAL_SUCCESS;
}

static Opal_Result directx12_devicePresent(Opal_Device this, Opal_Swapchain swapchain)
{
	assert(this);
	assert(swapchain);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	if (directx12_checkResult(device_ptr, S_OK) == OPAL_DEVICE_LOST)
		return OPAL_DEVICE_LOST;

	DirectX12_Swapchain *swapchain_ptr = (DirectX12_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)swapchain);
	assert(swapchain_ptr);

	UINT sync_interval = 0;
	if (swapchain_ptr->mode == OPAL_PRESENT_MODE_FIFO)
		sync_interval = 1;

	HRESULT hr = IDXGISwapChain3_Present(swapchain_ptr->swapchain, sync_interval, swapchain_ptr->present_flags);
	directx12_flushDebugMessages(device_ptr);

	if (FAILED(hr))
		return directx12_checkResult(device_ptr, hr);

	swapchain_ptr->current_index = IDXGISwapChain3_GetCurrentBackBufferIndex(swapchain_ptr->swapchain);

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdSetDescriptorHeap(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorHeap descriptor_heap)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);

	ID3D12DescriptorHeap *heaps[2] = {0};
	uint32_t num_heaps = 0;

	DirectX12_DescriptorHeap *heap_ptr = (DirectX12_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)descriptor_heap);
	assert(heap_ptr);

	if (heap_ptr->resource_memory)
		heaps[num_heaps++] = heap_ptr->resource_memory;

	if (heap_ptr->sampler_memory)
		heaps[num_heaps++] = heap_ptr->sampler_memory;
	
	ID3D12GraphicsCommandList6_SetDescriptorHeaps(command_buffer_ptr->list, num_heaps, heaps);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdBeginGraphicsPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_FramebufferDesc *framebuffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);
	assert(framebuffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	ID3D12Device *d3d12_device = device_ptr->device;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_NONE);

	if (barriers != NULL)
		directx12_cmdResourceBarrier(device_ptr, command_buffer_ptr, barriers);

	D3D12_RENDER_PASS_RENDER_TARGET_DESC color_render_targets[8] = {0};
	D3D12_RENDER_PASS_RENDER_TARGET_DESC *color_ptrs = NULL;
	UINT num_resolve_parameters = 0;
	memset(command_buffer_ptr->resolve_parameters, 0, sizeof(D3D12_RENDER_PASS_ENDING_ACCESS_RESOLVE_SUBRESOURCE_PARAMETERS) * 9);

	if (framebuffer->num_color_attachments > 0)
	{
		D3D12_CPU_DESCRIPTOR_HANDLE rtv_start = {0};
		ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(device_ptr->framebuffer_descriptor_heap.rtv_heap, &rtv_start);
		UINT stride = ID3D12Device_GetDescriptorHandleIncrementSize(d3d12_device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

		for (uint32_t i = 0; i < framebuffer->num_color_attachments; ++i)
		{
			const Opal_FramebufferAttachment *opal_attachment = &framebuffer->color_attachments[i];
			const DirectX12_TextureView *texture_view_ptr = (DirectX12_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)opal_attachment->texture_view);
			assert(texture_view_ptr);
			assert(texture_view_ptr->layer_count == 1);

			const DirectX12_TextureView *resolve_texture_view_ptr = (DirectX12_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)opal_attachment->resolve_texture_view);
			assert(resolve_texture_view_ptr == NULL || resolve_texture_view_ptr->layer_count == 1);

			D3D12_RENDER_PASS_RENDER_TARGET_DESC *attachment = &color_render_targets[i];

			// descriptor
			attachment->cpuDescriptor.ptr = rtv_start.ptr + stride * i;
			ID3D12Device_CreateRenderTargetView(d3d12_device, texture_view_ptr->texture, &texture_view_ptr->rtv_desc, attachment->cpuDescriptor);

			// beginning access
			attachment->BeginningAccess.Type = directx12_helperToBeginningAccessType(opal_attachment->load_op);
			attachment->BeginningAccess.Clear.ClearValue.Format = texture_view_ptr->rtv_desc.Format;

			assert(sizeof(FLOAT) * 4 == sizeof(Opal_ClearValue));
			memcpy(&attachment->BeginningAccess.Clear.ClearValue.Color, &opal_attachment->clear_value, sizeof(FLOAT) * 4);

			// ending access
			attachment->EndingAccess.Type = directx12_helperToEndingAccessType(opal_attachment->store_op);

			if (resolve_texture_view_ptr)
			{
				assert(num_resolve_parameters < 8);
				D3D12_RENDER_PASS_ENDING_ACCESS_RESOLVE_SUBRESOURCE_PARAMETERS *resolve_parameters = &command_buffer_ptr->resolve_parameters[num_resolve_parameters++];

				attachment->EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE;
				attachment->EndingAccess.Resolve.pSrcResource = texture_view_ptr->texture;
				attachment->EndingAccess.Resolve.pDstResource = resolve_texture_view_ptr->texture;
				attachment->EndingAccess.Resolve.SubresourceCount = 1;
				attachment->EndingAccess.Resolve.pSubresourceParameters = resolve_parameters;
				attachment->EndingAccess.Resolve.Format = resolve_texture_view_ptr->rtv_desc.Format;
				attachment->EndingAccess.Resolve.ResolveMode = D3D12_RESOLVE_MODE_AVERAGE;
				attachment->EndingAccess.Resolve.PreserveResolveSource = (opal_attachment->store_op == OPAL_STORE_OP_STORE);
			}
		}

		color_ptrs = &color_render_targets[0];
	}

	D3D12_RENDER_PASS_DEPTH_STENCIL_DESC depth_stencil_target = {0};
	D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *depth_stencil_ptr = NULL;

	if (framebuffer->depth_stencil_attachment)
	{
		const Opal_FramebufferAttachment *opal_attachment = framebuffer->depth_stencil_attachment;
		assert(opal_attachment->resolve_texture_view == OPAL_NULL_HANDLE);

		const DirectX12_TextureView *texture_view_ptr = (DirectX12_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)opal_attachment->texture_view);
		assert(texture_view_ptr);
		assert(texture_view_ptr->layer_count == 1);
		assert(texture_view_ptr->plane_count == opal_formatGetPlaneCount(texture_view_ptr->opal_format));

		// descriptor
		ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(device_ptr->framebuffer_descriptor_heap.dsv_heap, &depth_stencil_target.cpuDescriptor);
		ID3D12Device_CreateDepthStencilView(d3d12_device, texture_view_ptr->texture, &texture_view_ptr->dsv_desc, depth_stencil_target.cpuDescriptor);

		// beginning access
		depth_stencil_target.DepthBeginningAccess.Type = directx12_helperToBeginningAccessType(opal_attachment->load_op);
		depth_stencil_target.DepthBeginningAccess.Clear.ClearValue.Format = texture_view_ptr->rtv_desc.Format;
		depth_stencil_target.DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth = opal_attachment->clear_value.depth_stencil.depth;

		depth_stencil_target.StencilBeginningAccess.Type = directx12_helperToStencilBeginningAccessType(opal_attachment->load_op, texture_view_ptr->dsv_desc.Format);
		depth_stencil_target.StencilBeginningAccess.Clear.ClearValue.Format = texture_view_ptr->rtv_desc.Format;
		depth_stencil_target.StencilBeginningAccess.Clear.ClearValue.DepthStencil.Stencil = (UINT8)opal_attachment->clear_value.depth_stencil.stencil;

		// ending access
		depth_stencil_target.DepthEndingAccess.Type = directx12_helperToEndingAccessType(opal_attachment->store_op);
		depth_stencil_target.StencilEndingAccess.Type = directx12_helperToStencilEndingAccessType(opal_attachment->store_op, texture_view_ptr->dsv_desc.Format);

		depth_stencil_ptr = &depth_stencil_target;
	}

	command_buffer_ptr->pass = DIRECTX12_PASS_TYPE_GRAPHICS;
	ID3D12GraphicsCommandList6_BeginRenderPass(command_buffer_ptr->list, framebuffer->num_color_attachments, color_ptrs, depth_stencil_ptr, D3D12_RENDER_PASS_FLAG_ALLOW_UAV_WRITES);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdGraphicsSetPipelineLayout(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(command_buffer);
	assert(pipeline_layout);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_GRAPHICS);

	DirectX12_PipelineLayout *pipeline_layout_ptr = (DirectX12_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)pipeline_layout);
	assert(pipeline_layout_ptr);

	ID3D12GraphicsCommandList6 *d3d12_list = command_buffer_ptr->list;

	ID3D12GraphicsCommandList6_SetGraphicsRootSignature(d3d12_list, pipeline_layout_ptr->root_signature);

	command_buffer_ptr->pipeline_layout = pipeline_layout;
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdGraphicsSetPipeline(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_GraphicsPipeline pipeline)
{
	assert(this);
	assert(command_buffer);
	assert(pipeline);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	DirectX12_GraphicsPipeline *pipeline_ptr = (DirectX12_GraphicsPipeline *)opal_poolGetElement(&device_ptr->graphics_pipelines, (Opal_PoolHandle)pipeline);
	assert(pipeline_ptr);
	assert(pipeline_ptr->primitive_topology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED);

	ID3D12GraphicsCommandList6 *d3d12_list = command_buffer_ptr->list;

	ID3D12GraphicsCommandList6_SetPipelineState(d3d12_list, pipeline_ptr->pipeline_state);
	ID3D12GraphicsCommandList6_IASetPrimitiveTopology(d3d12_list, pipeline_ptr->primitive_topology);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdGraphicsSetDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	directx12_cmdSetDescriptorSet(device_ptr, command_buffer_ptr, index, descriptor_set, FALSE);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdGraphicsSetDynamicDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	directx12_cmdSetDynamicDescriptorSet(device_ptr, command_buffer_ptr, descriptor_set, num_dynamic_offsets, dynamic_offsets, FALSE);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdGraphicsSetVertexBuffers(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t first_index, uint32_t num_vertex_buffers, const Opal_VertexBufferView *vertex_buffers)
{
	assert(this);
	assert(command_buffer);
	assert(num_vertex_buffers > 0);
	assert(vertex_buffers);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_GRAPHICS);

	opal_bumpReset(&device_ptr->bump);
	uint32_t buffers_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(D3D12_VERTEX_BUFFER_VIEW) * num_vertex_buffers);

	D3D12_VERTEX_BUFFER_VIEW *buffer_views = (D3D12_VERTEX_BUFFER_VIEW *)(device_ptr->bump.data + buffers_offset);

	for (uint32_t i = 0; i < num_vertex_buffers; ++i)
	{
		DirectX12_Buffer *buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)vertex_buffers[i].buffer);
		assert(buffer_ptr);

		buffer_views[i].BufferLocation = buffer_ptr->address + vertex_buffers[i].offset;
		buffer_views[i].SizeInBytes = vertex_buffers[i].size;
		buffer_views[i].StrideInBytes = vertex_buffers[i].stride;
	}

	ID3D12GraphicsCommandList6_IASetVertexBuffers(command_buffer_ptr->list, first_index, num_vertex_buffers, buffer_views);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdGraphicsSetIndexBuffer(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_IndexBufferView index_buffer)
{
	assert(this);
	assert(command_buffer);
	assert(index_buffer.buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_GRAPHICS);

	DirectX12_Buffer *buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)index_buffer.buffer);
	assert(buffer_ptr);

	D3D12_INDEX_BUFFER_VIEW buffer_view = {0};
	buffer_view.BufferLocation = buffer_ptr->address + index_buffer.offset;
	buffer_view.SizeInBytes = index_buffer.size;
	buffer_view.Format = directx12_helperToDXGIIndexFormat(index_buffer.format);

	ID3D12GraphicsCommandList6_IASetIndexBuffer(command_buffer_ptr->list, &buffer_view);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdGraphicsSetViewport(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_Viewport viewport)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_GRAPHICS);

	D3D12_VIEWPORT d3d12_viewport = {0};
	d3d12_viewport.TopLeftX = viewport.x;
	d3d12_viewport.TopLeftY = viewport.y;
	d3d12_viewport.Width = viewport.width;
	d3d12_viewport.Height = viewport.height;
	d3d12_viewport.MinDepth = viewport.min_depth;
	d3d12_viewport.MaxDepth = viewport.max_depth;

	ID3D12GraphicsCommandList6_RSSetViewports(command_buffer_ptr->list, 1, &d3d12_viewport);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdGraphicsSetScissor(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_GRAPHICS);

	D3D12_RECT rect = {0};
	rect.left = x;
	rect.right = rect.left + width;
	rect.top = y;
	rect.bottom = rect.top + height;

	ID3D12GraphicsCommandList6_RSSetScissorRects(command_buffer_ptr->list, 1, &rect);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdGraphicsDraw(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_vertices, uint32_t num_instances, uint32_t base_vertex, uint32_t base_instance)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_GRAPHICS);

	ID3D12GraphicsCommandList6_DrawInstanced(command_buffer_ptr->list, num_vertices, num_instances, base_vertex, base_instance);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdGraphicsDrawIndexed(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_indices, uint32_t num_instances, uint32_t base_index, int32_t vertex_offset, uint32_t base_instance)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_GRAPHICS);

	ID3D12GraphicsCommandList6_DrawIndexedInstanced(command_buffer_ptr->list, num_indices, num_instances, base_index, vertex_offset, base_instance);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdGraphicsMeshletDispatch(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_threadgroups_x, uint32_t num_threadgroups_y, uint32_t num_threadgroups_z)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_GRAPHICS);

	ID3D12GraphicsCommandList6_DispatchMesh(command_buffer_ptr->list, num_threadgroups_x, num_threadgroups_y, num_threadgroups_z);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdEndGraphicsPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_GRAPHICS);

	ID3D12GraphicsCommandList6_EndRenderPass(command_buffer_ptr->list);

	command_buffer_ptr->pass = DIRECTX12_PASS_TYPE_NONE;

	if (barriers != NULL)
		directx12_cmdResourceBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdBeginComputePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_NONE);

	if (barriers != NULL)
		directx12_cmdResourceBarrier(device_ptr, command_buffer_ptr, barriers);

	command_buffer_ptr->pass = DIRECTX12_PASS_TYPE_COMPUTE;
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdComputeSetPipelineLayout(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(command_buffer);
	assert(pipeline_layout);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COMPUTE);

	DirectX12_PipelineLayout *pipeline_layout_ptr = (DirectX12_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)pipeline_layout);
	assert(pipeline_layout_ptr);

	ID3D12GraphicsCommandList6 *d3d12_list = command_buffer_ptr->list;
	ID3D12RootSignature *d3d12_root_signature = pipeline_layout_ptr->root_signature;

	ID3D12GraphicsCommandList6_SetComputeRootSignature(d3d12_list, d3d12_root_signature);

	command_buffer_ptr->pipeline_layout = pipeline_layout;
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdComputeSetPipeline(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_ComputePipeline pipeline)
{
	assert(this);
	assert(command_buffer);
	assert(pipeline);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COMPUTE);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	DirectX12_ComputePipeline *pipeline_ptr = (DirectX12_ComputePipeline *)opal_poolGetElement(&device_ptr->compute_pipelines, (Opal_PoolHandle)pipeline);
	assert(pipeline_ptr);

	ID3D12GraphicsCommandList6 *d3d12_list = command_buffer_ptr->list;

	ID3D12GraphicsCommandList6_SetPipelineState(d3d12_list, pipeline_ptr->pipeline_state);

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdComputeSetDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COMPUTE);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	directx12_cmdSetDescriptorSet(device_ptr, command_buffer_ptr, index, descriptor_set, TRUE);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdComputeSetDynamicDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COMPUTE);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	directx12_cmdSetDynamicDescriptorSet(device_ptr, command_buffer_ptr, descriptor_set, num_dynamic_offsets, dynamic_offsets, TRUE);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdComputeMemoryBarrier(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_MemoryBarrierDesc *barriers)
{
	assert(this);
	assert(command_buffer);
	assert(barriers);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COMPUTE);

	directx12_cmdMemoryBarrier(device_ptr, command_buffer_ptr, barriers);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdComputeDispatch(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_threadgroups_x, uint32_t num_threadgroups_y, uint32_t num_threadgroups_z)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COMPUTE);

	ID3D12GraphicsCommandList6_Dispatch(command_buffer_ptr->list, num_threadgroups_x, num_threadgroups_y, num_threadgroups_z);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdEndComputePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COMPUTE);

	command_buffer_ptr->pass = DIRECTX12_PASS_TYPE_NONE;

	if (barriers != NULL)
		directx12_cmdResourceBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdBeginRaytracePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_NONE);

	if (barriers != NULL)
		directx12_cmdResourceBarrier(device_ptr, command_buffer_ptr, barriers);

	command_buffer_ptr->pass = DIRECTX12_PASS_TYPE_RAYTRACE;
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdRaytraceSetPipelineLayout(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(command_buffer);
	assert(pipeline_layout);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_RAYTRACE);

	DirectX12_PipelineLayout *pipeline_layout_ptr = (DirectX12_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)pipeline_layout);
	assert(pipeline_layout_ptr);

	ID3D12GraphicsCommandList6 *d3d12_list = command_buffer_ptr->list;
	ID3D12RootSignature *d3d12_root_signature = pipeline_layout_ptr->root_signature;

	ID3D12GraphicsCommandList6_SetComputeRootSignature(d3d12_list, d3d12_root_signature);

	command_buffer_ptr->pipeline_layout = pipeline_layout;
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdRaytraceSetPipeline(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_RaytracePipeline pipeline)
{
	assert(this);
	assert(command_buffer);
	assert(pipeline);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_RAYTRACE);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	DirectX12_RaytracePipeline *pipeline_ptr = (DirectX12_RaytracePipeline *)opal_poolGetElement(&device_ptr->raytrace_pipelines, (Opal_PoolHandle)pipeline);
	assert(pipeline_ptr);

	ID3D12GraphicsCommandList6 *d3d12_list = command_buffer_ptr->list;

	ID3D12GraphicsCommandList6_SetPipelineState1(d3d12_list, pipeline_ptr->state_object);

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdRaytraceSetDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_RAYTRACE);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	directx12_cmdSetDescriptorSet(device_ptr, command_buffer_ptr, index, descriptor_set, TRUE);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdRaytraceSetDynamicDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_RAYTRACE);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	directx12_cmdSetDynamicDescriptorSet(device_ptr, command_buffer_ptr, descriptor_set, num_dynamic_offsets, dynamic_offsets, TRUE);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdRaytraceSetShaderBindingTable(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_ShaderBindingTable shader_binding_table)
{
	assert(this);
	assert(command_buffer);
	assert(shader_binding_table);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_RAYTRACE);

	DirectX12_ShaderBindingTable *shader_binding_table_ptr = (DirectX12_ShaderBindingTable *)opal_poolGetElement(&device_ptr->shader_binding_tables, (Opal_PoolHandle)shader_binding_table);
	assert(shader_binding_table_ptr);
	assert(shader_binding_table_ptr->buffer != NULL);
	assert(shader_binding_table_ptr->buffer_ptr != NULL);

	command_buffer_ptr->raygen_entry = shader_binding_table_ptr->raygen_entry;
	command_buffer_ptr->intersection_entry = shader_binding_table_ptr->intersection_entry;
	command_buffer_ptr->miss_entry = shader_binding_table_ptr->miss_entry;

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdRaytraceMemoryBarrier(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_MemoryBarrierDesc *barriers)
{
	assert(this);
	assert(command_buffer);
	assert(barriers);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COMPUTE);

	directx12_cmdMemoryBarrier(device_ptr, command_buffer_ptr, barriers);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdRaytraceDispatch(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t width, uint32_t height, uint32_t depth)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_RAYTRACE);

	uint32_t handle_size = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
	uint32_t handle_alignment = D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT;

	uint32_t aligned_handle_size = alignUp(handle_size, handle_alignment);

	D3D12_DISPATCH_RAYS_DESC desc = {0};
	desc.Width = width;
	desc.Height = height;
	desc.Depth = depth;

	if (command_buffer_ptr->raygen_entry > 0)
	{
		assert(isAlignedul(command_buffer_ptr->raygen_entry, D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT));

		desc.RayGenerationShaderRecord.StartAddress = command_buffer_ptr->raygen_entry;
		desc.RayGenerationShaderRecord.SizeInBytes = aligned_handle_size;
	}

	if (command_buffer_ptr->miss_entry > 0)
	{
		assert(isAlignedul(command_buffer_ptr->miss_entry, D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT));

		desc.MissShaderTable.StartAddress = command_buffer_ptr->miss_entry;
		desc.MissShaderTable.SizeInBytes = aligned_handle_size;
		desc.MissShaderTable.StrideInBytes = aligned_handle_size;
	}

	if (command_buffer_ptr->intersection_entry > 0)
	{
		assert(isAlignedul(command_buffer_ptr->intersection_entry, D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT));

		desc.HitGroupTable.StartAddress = command_buffer_ptr->intersection_entry;
		desc.HitGroupTable.SizeInBytes = aligned_handle_size;
		desc.HitGroupTable.StrideInBytes = aligned_handle_size;
	}

	ID3D12GraphicsCommandList6_DispatchRays(command_buffer_ptr->list, &desc);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdEndRaytracePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_RAYTRACE);

	command_buffer_ptr->pass = DIRECTX12_PASS_TYPE_NONE;

	if (barriers != NULL)
		directx12_cmdResourceBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdBeginCopyPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_NONE);

	if (barriers != NULL)
		directx12_cmdResourceBarrier(device_ptr, command_buffer_ptr, barriers);

	command_buffer_ptr->pass = DIRECTX12_PASS_TYPE_COPY;
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdCopyBufferToBuffer(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_Buffer src_buffer, uint64_t src_offset, Opal_Buffer dst_buffer, uint64_t dst_offset, uint64_t size)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COPY);

	DirectX12_Buffer *src_buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)src_buffer);
	assert(src_buffer_ptr);

	DirectX12_Buffer *dst_buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)dst_buffer);
	assert(dst_buffer_ptr);

	ID3D12GraphicsCommandList6_CopyBufferRegion(command_buffer_ptr->list, dst_buffer_ptr->buffer, dst_offset, src_buffer_ptr->buffer, src_offset, size);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdCopyBufferToTexture(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_BufferTextureRegion src, Opal_TextureRegion dst, Opal_Extent3D size)
{
	assert(this);
	assert(command_buffer);
	assert(src.slice_size >= (uint64_t)src.row_size * src.num_rows);
	assert(size.depth == 1 || src.slice_size == (uint64_t)src.row_size * src.num_rows);
	assert(dst.layer_count > 0);
	assert(dst.layer_count == 1 || isAlignedul(src.slice_size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT));

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COPY);

	DirectX12_Buffer *src_buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)src.buffer);
	assert(src_buffer_ptr);

	DirectX12_Texture *dst_texture_ptr = (DirectX12_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)dst.texture);
	assert(dst_texture_ptr);
	assert(dst.mip < dst_texture_ptr->mip_count);
	assert(dst.plane < dst_texture_ptr->plane_count);
	assert(dst.base_layer + dst.layer_count <= dst_texture_ptr->layer_count);
	assert(dst_texture_ptr->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D || (dst.offset.z == 0 && size.depth == 1));

	Opal_FormatBlock block = opal_formatGetBlock(opal_formatToPlaneCopyFormat(dst_texture_ptr->opal_format, dst.plane));
	assert(block.size > 0);

	D3D12_TEXTURE_COPY_LOCATION src_location = {0};
	src_location.pResource = src_buffer_ptr->buffer;
	src_location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	src_location.PlacedFootprint.Footprint.Format = directx12_helperToFootprintFormat(dst_texture_ptr->format, dst.plane);
	src_location.PlacedFootprint.Footprint.Width = alignUp(size.width, block.width);
	src_location.PlacedFootprint.Footprint.Height = src.num_rows * block.height;
	src_location.PlacedFootprint.Footprint.Depth = size.depth;
	src_location.PlacedFootprint.Footprint.RowPitch = src.row_size;

	D3D12_TEXTURE_COPY_LOCATION dst_location = {0};
	dst_location.pResource = dst_texture_ptr->texture;
	dst_location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

	D3D12_BOX src_region = {0};
	src_region.right = alignUp(size.width, block.width);
	src_region.bottom = alignUp(size.height, block.height);
	src_region.back = size.depth;

	for (UINT i = 0; i < dst.layer_count; ++i)
	{
		src_location.PlacedFootprint.Offset = src.offset + i * src.slice_size;
		dst_location.SubresourceIndex = directx12_helperToSubresourceIndex(dst.mip, dst.base_layer + i, dst.plane, dst_texture_ptr->mip_count, dst_texture_ptr->layer_count);

		ID3D12GraphicsCommandList6_CopyTextureRegion(
			command_buffer_ptr->list,
			&dst_location,
			dst.offset.x,
			dst.offset.y,
			dst.offset.z,
			&src_location,
			&src_region
		);
	}

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdCopyTextureToBuffer(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_TextureRegion src, Opal_BufferTextureRegion dst, Opal_Extent3D size)
{
	assert(this);
	assert(command_buffer);
	assert(src.layer_count > 0);
	assert(dst.slice_size >= (uint64_t)dst.row_size * dst.num_rows);
	assert(size.depth == 1 || dst.slice_size == (uint64_t)dst.row_size * dst.num_rows);
	assert(src.layer_count == 1 || isAlignedul(dst.slice_size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT));

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COPY);

	DirectX12_Texture *src_texture_ptr = (DirectX12_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)src.texture);
	assert(src_texture_ptr);
	assert(src.mip < src_texture_ptr->mip_count);
	assert(src.plane < src_texture_ptr->plane_count);
	assert(src.base_layer + src.layer_count <= src_texture_ptr->layer_count);
	assert(src_texture_ptr->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D || (src.offset.z == 0 && size.depth == 1));

	DirectX12_Buffer *dst_buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)dst.buffer);
	assert(dst_buffer_ptr);

	Opal_FormatBlock block = opal_formatGetBlock(opal_formatToPlaneCopyFormat(src_texture_ptr->opal_format, src.plane));
	assert(block.size > 0);

	D3D12_TEXTURE_COPY_LOCATION src_location = {0};
	src_location.pResource = src_texture_ptr->texture;
	src_location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

	D3D12_BOX src_region = {0};
	src_region.left = src.offset.x;
	src_region.top = src.offset.y;
	src_region.front = src.offset.z;
	src_region.right = src_region.left + size.width;
	src_region.bottom = src_region.top + size.height;
	src_region.back = src_region.front + size.depth;

	D3D12_TEXTURE_COPY_LOCATION dst_location = {0};
	dst_location.pResource = dst_buffer_ptr->buffer;
	dst_location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst_location.PlacedFootprint.Footprint.Format = directx12_helperToFootprintFormat(src_texture_ptr->format, src.plane);
	dst_location.PlacedFootprint.Footprint.Width = alignUp(size.width, block.width);
	dst_location.PlacedFootprint.Footprint.Height = dst.num_rows * block.height;
	dst_location.PlacedFootprint.Footprint.Depth = size.depth;
	dst_location.PlacedFootprint.Footprint.RowPitch = dst.row_size;

	for (UINT i = 0; i < src.layer_count; ++i)
	{
		src_location.SubresourceIndex = directx12_helperToSubresourceIndex(src.mip, src.base_layer + i, src.plane, src_texture_ptr->mip_count, src_texture_ptr->layer_count);
		dst_location.PlacedFootprint.Offset = dst.offset + i * dst.slice_size;

		ID3D12GraphicsCommandList6_CopyTextureRegion(
			command_buffer_ptr->list,
			&dst_location,
			0,
			0,
			0,
			&src_location,
			&src_region
		);
	}

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdCopyTextureToTexture(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_TextureRegion src, Opal_TextureRegion dst, Opal_Extent3D size)
{
	assert(this);
	assert(command_buffer);
	assert(src.plane == 0);
	assert(src.layer_count > 0);
	assert(dst.plane == 0);
	assert(dst.layer_count > 0);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COPY);

	DirectX12_Texture *src_texture_ptr = (DirectX12_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)src.texture);
	assert(src_texture_ptr);
	assert(src.mip < src_texture_ptr->mip_count);

	DirectX12_Texture *dst_texture_ptr = (DirectX12_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)dst.texture);
	assert(dst_texture_ptr);
	assert(dst.mip < dst_texture_ptr->mip_count);
	assert(src_texture_ptr->plane_count == dst_texture_ptr->plane_count);

	BOOL src_volume = (src_texture_ptr->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
	BOOL dst_volume = (dst_texture_ptr->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);

	assert(src.base_layer + src.layer_count <= src_texture_ptr->layer_count);
	assert(src_volume || src.offset.z == 0);
	assert(dst.base_layer + dst.layer_count <= dst_texture_ptr->layer_count);
	assert(dst_volume || dst.offset.z == 0);
	assert(src_volume || dst_volume || size.depth == 1);
	assert((src_volume ? size.depth : src.layer_count) == (dst_volume ? size.depth : dst.layer_count));

	D3D12_TEXTURE_COPY_LOCATION src_location = {0};
	src_location.pResource = src_texture_ptr->texture;
	src_location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

	D3D12_TEXTURE_COPY_LOCATION dst_location = {0};
	dst_location.pResource = dst_texture_ptr->texture;
	dst_location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

	UINT src_layer = src.base_layer;
	UINT dst_layer = dst.base_layer;
	UINT src_z = src.offset.z;
	UINT dst_z = dst.offset.z;

	D3D12_BOX src_region = {0};
	src_region.left = src.offset.x;
	src_region.top = src.offset.y;
	src_region.right = src_region.left + size.width;
	src_region.bottom = src_region.top + size.height;

	if (src_volume && dst_volume)
	{
		assert(src_texture_ptr->plane_count == 1);

		src_region.front = src_z;
		src_region.back = src_z + size.depth;

		src_location.SubresourceIndex = directx12_helperToSubresourceIndex(src.mip, src_layer, 0, src_texture_ptr->mip_count, src_texture_ptr->layer_count);
		dst_location.SubresourceIndex = directx12_helperToSubresourceIndex(dst.mip, dst_layer, 0, dst_texture_ptr->mip_count, dst_texture_ptr->layer_count);

		ID3D12GraphicsCommandList6_CopyTextureRegion(
			command_buffer_ptr->list,
			&dst_location,
			dst.offset.x,
			dst.offset.y,
			dst_z,
			&src_location,
			&src_region
		);

		return OPAL_SUCCESS;
	}

	UINT num_images = src_volume ? dst.layer_count : src.layer_count;

	for (UINT i = 0; i < num_images; ++i)
	{
		src_region.front = src_z;
		src_region.back = src_z + 1;

		for (UINT plane = 0; plane < src_texture_ptr->plane_count; ++plane)
		{
			src_location.SubresourceIndex = directx12_helperToSubresourceIndex(src.mip, src_layer, plane, src_texture_ptr->mip_count, src_texture_ptr->layer_count);
			dst_location.SubresourceIndex = directx12_helperToSubresourceIndex(dst.mip, dst_layer, plane, dst_texture_ptr->mip_count, dst_texture_ptr->layer_count);

			ID3D12GraphicsCommandList6_CopyTextureRegion(
				command_buffer_ptr->list,
				&dst_location,
				dst.offset.x,
				dst.offset.y,
				dst_z,
				&src_location,
				&src_region
			);
		}

		src_layer += !src_volume;
		src_z += src_volume;

		dst_layer += !dst_volume;
		dst_z += dst_volume;
	}

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdEndCopyPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_COPY);

	command_buffer_ptr->pass = DIRECTX12_PASS_TYPE_NONE;

	if (barriers != NULL)
		directx12_cmdResourceBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdBeginAccelerationStructurePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_NONE);

	if (barriers != NULL)
		directx12_cmdResourceBarrier(device_ptr, command_buffer_ptr, barriers);

	command_buffer_ptr->pass = DIRECTX12_PASS_TYPE_ACCELERATION_STRUCTURE;
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdAccelerationStructureBuild(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_AccelerationStructureBuildDesc *desc)
{
	assert(this);
	assert(command_buffer);
	assert(desc);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_ACCELERATION_STRUCTURE);

	DirectX12_AccelerationStructure *dst_acceleration_structure_ptr = (DirectX12_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)desc->dst_acceleration_structure);
	assert(dst_acceleration_structure_ptr);

	dst_acceleration_structure_ptr->allow_compaction = (desc->build_flags & OPAL_ACCELERATION_STRUCTURE_BUILD_FLAGS_ALLOW_COMPACTION) != 0;

	const DirectX12_AccelerationStructure *src_acceleration_structure_ptr = (DirectX12_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)desc->src_acceleration_structure);

	const DirectX12_Buffer *scratch_buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)desc->scratch_buffer.buffer);
	assert(scratch_buffer_ptr);

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build_desc = {0};

	build_desc.Inputs.Type = directx12_helperToAccelerationStructureType(desc->type);
	build_desc.Inputs.Flags = directx12_helperToAccelerationStructureBuildFlags(desc->build_flags);
	build_desc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	build_desc.DestAccelerationStructureData = dst_acceleration_structure_ptr->address;
	build_desc.ScratchAccelerationStructureData = scratch_buffer_ptr->address + desc->scratch_buffer.offset;

	if (src_acceleration_structure_ptr)
		build_desc.SourceAccelerationStructureData = src_acceleration_structure_ptr->address;

	if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL)
	{
		uint32_t num_geometries = desc->input.bottom_level.num_geometries;

		opal_bumpReset(&device_ptr->bump);
		uint32_t geometries_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(D3D12_RAYTRACING_GEOMETRY_DESC) * num_geometries);

		D3D12_RAYTRACING_GEOMETRY_DESC *geometries = (D3D12_RAYTRACING_GEOMETRY_DESC *)(device_ptr->bump.data + geometries_offset);
		memset(geometries, 0, sizeof(D3D12_RAYTRACING_GEOMETRY_DESC) * num_geometries);

		build_desc.Inputs.NumDescs = desc->input.bottom_level.num_geometries;
		build_desc.Inputs.pGeometryDescs = geometries;

		for (uint32_t j = 0; j < num_geometries; ++j)
		{
			const Opal_AccelerationStructureGeometry *opal_geometry = &desc->input.bottom_level.geometries[j];
			D3D12_RAYTRACING_GEOMETRY_DESC *geometry = &geometries[j];

			geometry->Type = directx12_helperToAccelerationStructureGeometryType(opal_geometry->type);
			geometry->Flags = directx12_helperToAccelerationStructureGeometryFlags(opal_geometry->flags);

			if (opal_geometry->type == OPAL_ACCELERATION_STRUCTURE_GEOMETRY_TYPE_TRIANGLES)
			{
				const Opal_AccelerationStructureGeometryDataTriangles *opal_triangles = &opal_geometry->data.triangles;
				D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC *triangles = &geometry->Triangles;

				const DirectX12_Buffer *vertex_buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)opal_triangles->vertex_buffer.buffer);
				assert(vertex_buffer_ptr);

				const DirectX12_Buffer *index_buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)opal_triangles->index_buffer.buffer);

				triangles->IndexFormat = directx12_helperToDXGIIndexFormat(opal_triangles->index_format);
				triangles->VertexFormat = directx12_helperToDXGIVertexFormat(opal_triangles->vertex_format);
				triangles->IndexCount = opal_triangles->num_indices;
				triangles->VertexCount = opal_triangles->num_vertices;
				triangles->VertexBuffer.StartAddress = vertex_buffer_ptr->address + opal_triangles->vertex_buffer.offset;
				triangles->VertexBuffer.StrideInBytes = opal_triangles->vertex_stride;

				if (index_buffer_ptr)
					triangles->IndexBuffer = index_buffer_ptr->address + opal_triangles->index_buffer.offset;
			}
			else if (opal_geometry->type == OPAL_ACCELERATION_STRUCTURE_GEOMETRY_TYPE_AABBS)
			{
				const Opal_AccelerationStructureGeometryDataAABBs *opal_aabbs = &opal_geometry->data.aabbs;
				D3D12_RAYTRACING_GEOMETRY_AABBS_DESC *aabbs = &geometry->AABBs;

				const DirectX12_Buffer *entries_buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)opal_aabbs->entries_buffer.buffer);
				assert(entries_buffer_ptr);

				aabbs->AABBCount = opal_aabbs->num_entries;
				aabbs->AABBs.StartAddress = entries_buffer_ptr->address + opal_aabbs->entries_buffer.offset;
				aabbs->AABBs.StrideInBytes = opal_aabbs->stride;
			}
			else
				assert(0);
		}
	}
	else if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL)
	{
		const Opal_AccelerationStructureBuildInputTopLevel *input = &desc->input.top_level;
		const DirectX12_Buffer *instances_buffer_ptr = (DirectX12_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)input->instance_buffer.buffer);
		assert(instances_buffer_ptr);

		build_desc.Inputs.NumDescs = desc->input.top_level.num_instances;
		build_desc.Inputs.InstanceDescs = instances_buffer_ptr->address + input->instance_buffer.offset;
	}
	else
		assert(0);

	ID3D12GraphicsCommandList6_BuildRaytracingAccelerationStructure(command_buffer_ptr->list, &build_desc, 0, NULL);

	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdAccelerationStructureCopy(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_AccelerationStructureCopyDesc *desc)
{
	assert(this);
	assert(command_buffer);
	assert(desc);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;

	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_ACCELERATION_STRUCTURE);

	const DirectX12_AccelerationStructure *src_acceleration_structure_ptr = (DirectX12_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)desc->src_acceleration_structure);
	assert(src_acceleration_structure_ptr);

	const DirectX12_AccelerationStructure *dst_acceleration_structure_ptr = (DirectX12_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)desc->dst_acceleration_structure);
	assert(dst_acceleration_structure_ptr);

	D3D12_GPU_VIRTUAL_ADDRESS src_address = src_acceleration_structure_ptr->address;
	D3D12_GPU_VIRTUAL_ADDRESS dst_address = dst_acceleration_structure_ptr->address;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE copy_mode = directx12_helperToAccelerationStructureCopyMode(desc->copy_mode);

	ID3D12GraphicsCommandList6_CopyRaytracingAccelerationStructure(command_buffer_ptr->list, dst_address, src_address, copy_mode);
	return OPAL_SUCCESS;
}

static Opal_Result directx12_deviceCmdEndAccelerationStructurePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	DirectX12_Device *device_ptr = (DirectX12_Device *)this;
	DirectX12_CommandBuffer *command_buffer_ptr = (DirectX12_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == DIRECTX12_PASS_TYPE_ACCELERATION_STRUCTURE);

	command_buffer_ptr->pass = DIRECTX12_PASS_TYPE_NONE;

	if (barriers != NULL)
		directx12_cmdResourceBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

/*
 */
static Opal_DeviceTable device_vtbl =
{
	directx12_deviceGetInfo,
	directx12_deviceGetQueue,
	directx12_deviceGetAccelerationStructurePrebuildInfo,
	directx12_deviceGetBufferTextureLayout,
	directx12_deviceGetSupportedSurfaceFormats,
	directx12_deviceGetSupportedPresentModes,
	directx12_deviceGetPreferredSurfaceFormat,
	directx12_deviceGetPreferredSurfacePresentMode,

	directx12_deviceCreateSemaphore,
	directx12_deviceCreateFence,
	directx12_deviceCreateBuffer,
	directx12_deviceCreateTexture,
	directx12_deviceCreateTextureView,
	directx12_deviceCreateSampler,
	directx12_deviceCreateAccelerationStructure,
	directx12_deviceCreateShaderBindingTable,
	directx12_deviceCreateCommandAllocator,
	directx12_deviceCreateCommandBuffer,
	directx12_deviceCreateShader,
	directx12_deviceCreateDescriptorHeap,
	directx12_deviceCreateDescriptorSetLayout,
	directx12_deviceCreatePipelineLayout,
	directx12_deviceCreateGraphicsPipeline,
	directx12_deviceCreateMeshletPipeline,
	directx12_deviceCreateComputePipeline,
	directx12_deviceCreateRaytracePipeline,
	directx12_deviceCreateSwapchain,

	directx12_deviceDestroySemaphore,
	directx12_deviceDestroyFence,
	directx12_deviceDestroyBuffer,
	directx12_deviceDestroyTexture,
	directx12_deviceDestroyTextureView,
	directx12_deviceDestroySampler,
	directx12_deviceDestroyAccelerationStructure,
	directx12_deviceDestroyShaderBindingTable,
	directx12_deviceDestroyCommandAllocator,
	directx12_deviceDestroyCommandBuffer,
	directx12_deviceDestroyShader,
	directx12_deviceDestroyDescriptorHeap,
	directx12_deviceDestroyDescriptorSetLayout,
	directx12_deviceDestroyPipelineLayout,
	directx12_deviceDestroyGraphicsPipeline,
	directx12_deviceDestroyComputePipeline,
	directx12_deviceDestroyRaytracePipeline,
	directx12_deviceDestroySwapchain,
	directx12_deviceDestroy,

	directx12_deviceBuildShaderBindingTable,
	directx12_deviceBuildAccelerationStructureInstanceBuffer,
	directx12_deviceResetCommandAllocator,
	directx12_deviceAllocateDescriptorSet,
	directx12_deviceFreeDescriptorSet,
	directx12_deviceMapBuffer,
	directx12_deviceUnmapBuffer,
	directx12_deviceWriteBuffer,
	directx12_deviceUpdateDescriptorSet,
	directx12_deviceBeginCommandBuffer,
	directx12_deviceEndCommandBuffer,
	directx12_deviceQuerySemaphore,
	directx12_deviceSignalSemaphore,
	directx12_deviceWaitSemaphore,
	directx12_deviceWaitQueue,
	directx12_deviceWaitIdle,
	directx12_deviceSubmit,
	directx12_deviceAcquire,
	directx12_devicePresent,

	directx12_deviceCmdSetDescriptorHeap,

	directx12_deviceCmdBeginGraphicsPass,
	directx12_deviceCmdGraphicsSetPipelineLayout,
	directx12_deviceCmdGraphicsSetPipeline,
	directx12_deviceCmdGraphicsSetDescriptorSet,
	directx12_deviceCmdGraphicsSetDynamicDescriptorSet,
	directx12_deviceCmdGraphicsSetVertexBuffers,
	directx12_deviceCmdGraphicsSetIndexBuffer,
	directx12_deviceCmdGraphicsSetViewport,
	directx12_deviceCmdGraphicsSetScissor,
	directx12_deviceCmdGraphicsDraw,
	directx12_deviceCmdGraphicsDrawIndexed,
	directx12_deviceCmdGraphicsMeshletDispatch,
	directx12_deviceCmdEndGraphicsPass,

	directx12_deviceCmdBeginComputePass,
	directx12_deviceCmdComputeSetPipelineLayout,
	directx12_deviceCmdComputeSetPipeline,
	directx12_deviceCmdComputeSetDescriptorSet,
	directx12_deviceCmdComputeSetDynamicDescriptorSet,
	directx12_deviceCmdComputeMemoryBarrier,
	directx12_deviceCmdComputeDispatch,
	directx12_deviceCmdEndComputePass,

	directx12_deviceCmdBeginRaytracePass,
	directx12_deviceCmdRaytraceSetPipelineLayout,
	directx12_deviceCmdRaytraceSetPipeline,
	directx12_deviceCmdRaytraceSetDescriptorSet,
	directx12_deviceCmdRaytraceSetDynamicDescriptorSet,
	directx12_deviceCmdRaytraceSetShaderBindingTable,
	directx12_deviceCmdRaytraceMemoryBarrier,
	directx12_deviceCmdRaytraceDispatch,
	directx12_deviceCmdEndRaytracePass,

	directx12_deviceCmdBeginCopyPass,
	directx12_deviceCmdCopyBufferToBuffer,
	directx12_deviceCmdCopyBufferToTexture,
	directx12_deviceCmdCopyTextureToBuffer,
	directx12_deviceCmdCopyTextureToTexture,
	directx12_deviceCmdEndCopyPass,

	directx12_deviceCmdBeginAccelerationStructurePass,
	directx12_deviceCmdAccelerationStructureBuild,
	directx12_deviceCmdAccelerationStructureCopy,
	directx12_deviceCmdEndAccelerationStructurePass,
};

/*
 */
Opal_Result directx12_opalGetDeviceTable(Opal_DeviceTable *device_table)
{
	assert(device_table);

	memcpy(device_table, &device_vtbl, sizeof(Opal_DeviceTable));
	return OPAL_SUCCESS;
}

Opal_Result directx12_deviceInitialize(DirectX12_Device *device_ptr, DirectX12_Instance *instance_ptr, IDXGIAdapter1 *adapter, ID3D12Device *device)
{
	assert(instance_ptr);
	assert(device_ptr);
	assert(adapter);
	assert(device);

	OPAL_UNUSED(instance_ptr);

	// vtable
	device_ptr->vtbl = &device_vtbl;

	// data
	device_ptr->instance = instance_ptr;
	device_ptr->adapter = adapter;
	device_ptr->device = device;
	device_ptr->lost = 0;
	device_ptr->info_queue = NULL;
	device_ptr->info_queue1 = NULL;
	device_ptr->info_queue1_cookie = 0;

	// max dynamic descriptors
	Opal_DeviceInfo info = {0};
	directx12_helperFillDeviceInfo(adapter, device, &info);

	device_ptr->max_dynamic_buffers = info.limits.max_dynamic_buffers;

	// info queue
	if (instance_ptr->debug != NULL)
	{
		ID3D12Device_QueryInterface(device, &IID_ID3D12InfoQueue, (void **)&device_ptr->info_queue);
		ID3D12Device_QueryInterface(device, &IID_ID3D12InfoQueue1, (void **)&device_ptr->info_queue1);

		if (device_ptr->info_queue != NULL)
		{
			D3D12_MESSAGE_SEVERITY severities[] = {D3D12_MESSAGE_SEVERITY_CORRUPTION, D3D12_MESSAGE_SEVERITY_ERROR, D3D12_MESSAGE_SEVERITY_WARNING};
			D3D12_MESSAGE_ID ids[] = {D3D12_MESSAGE_ID_DEVICE_REMOVAL_PROCESS_AT_FAULT, D3D12_MESSAGE_ID_DEVICE_REMOVAL_PROCESS_POSSIBLY_AT_FAULT, D3D12_MESSAGE_ID_DEVICE_REMOVAL_PROCESS_NOT_AT_FAULT};

			D3D12_INFO_QUEUE_FILTER filter = {0};
			filter.AllowList.NumSeverities = sizeof(severities) / sizeof(severities[0]);
			filter.AllowList.pSeverityList = severities;
			filter.AllowList.NumIDs = sizeof(ids) / sizeof(ids[0]);
			filter.AllowList.pIDList = ids;

			HRESULT hr = ID3D12InfoQueue_PushStorageFilter(device_ptr->info_queue, &filter);
			assert(SUCCEEDED(hr));

			OPAL_UNUSED(hr);
		}

		if (device_ptr->info_queue1 != NULL)
		{
			HRESULT hr = ID3D12InfoQueue1_RegisterMessageCallback(device_ptr->info_queue1, directx12_debugMessageCallback, D3D12_MESSAGE_CALLBACK_FLAG_NONE, instance_ptr, &device_ptr->info_queue1_cookie);
			assert(SUCCEEDED(hr));

			OPAL_UNUSED(hr);
		}
	}

	// allocator
	Opal_Result result = directx12_allocatorInitialize(device_ptr, instance_ptr->heap_size, instance_ptr->max_heap_allocations, instance_ptr->max_heaps);
	assert(result == OPAL_SUCCESS);

	// device engine info
	result = directx12_helperFillDeviceEnginesInfo(&device_ptr->device_engines_info);
	assert(result == OPAL_SUCCESS);

	// framebuffer descriptor heap
	result = directx12_createFramebufferDescriptorHeap(device_ptr, &device_ptr->framebuffer_descriptor_heap);
	assert(result == OPAL_SUCCESS);

	// bump
	opal_bumpInitialize(&device_ptr->bump, 256);

	// pools
	opal_poolInitialize(&device_ptr->queues, sizeof(DirectX12_Queue), 32);
	opal_poolInitialize(&device_ptr->semaphores, sizeof(DirectX12_Semaphore), 32);
	opal_poolInitialize(&device_ptr->fences, sizeof(DirectX12_Fence), 32);
	opal_poolInitialize(&device_ptr->buffers, sizeof(DirectX12_Buffer), 32);
	opal_poolInitialize(&device_ptr->textures, sizeof(DirectX12_Texture), 32);
	opal_poolInitialize(&device_ptr->texture_views, sizeof(DirectX12_TextureView), 32);
	opal_poolInitialize(&device_ptr->samplers, sizeof(DirectX12_Sampler), 32);
	opal_poolInitialize(&device_ptr->acceleration_structures, sizeof(DirectX12_AccelerationStructure), 32);
	opal_poolInitialize(&device_ptr->shader_binding_tables, sizeof(DirectX12_ShaderBindingTable), 32);
	opal_poolInitialize(&device_ptr->command_allocators, sizeof(DirectX12_CommandAllocator), 32);
	opal_poolInitialize(&device_ptr->command_buffers, sizeof(DirectX12_CommandBuffer), 32);
	opal_poolInitialize(&device_ptr->shaders, sizeof(DirectX12_Shader), 32);
	opal_poolInitialize(&device_ptr->descriptor_heaps, sizeof(DirectX12_DescriptorHeap), 32);
	opal_poolInitialize(&device_ptr->descriptor_set_layouts, sizeof(DirectX12_DescriptorSetLayout), 32);
	opal_poolInitialize(&device_ptr->descriptor_sets, sizeof(DirectX12_DescriptorSet), 32);
	opal_poolInitialize(&device_ptr->pipeline_layouts, sizeof(DirectX12_PipelineLayout), 32);
	opal_poolInitialize(&device_ptr->graphics_pipelines, sizeof(DirectX12_GraphicsPipeline), 32);
	opal_poolInitialize(&device_ptr->compute_pipelines, sizeof(DirectX12_ComputePipeline), 32);
	opal_poolInitialize(&device_ptr->raytrace_pipelines, sizeof(DirectX12_RaytracePipeline), 32);
	opal_poolInitialize(&device_ptr->swapchains, sizeof(DirectX12_Swapchain), 32);

	// queues
	const DirectX12_DeviceEnginesInfo *engines_info = &device_ptr->device_engines_info;

	static D3D12_COMMAND_LIST_TYPE queue_types[OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX] =
	{
		D3D12_COMMAND_LIST_TYPE_DIRECT,
		D3D12_COMMAND_LIST_TYPE_COMPUTE,
		D3D12_COMMAND_LIST_TYPE_COPY,
	};

	for (uint32_t i = 0; i < OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX; ++i)
	{
		uint32_t queue_count = engines_info->queue_counts[i];

		DirectX12_Queue queue = {0};
		D3D12_COMMAND_QUEUE_DESC desc = {0};
		desc.Type = queue_types[i];

		Opal_Queue *queue_handles = (Opal_Queue *)malloc(sizeof(Opal_Queue) * queue_count);

		for (uint32_t j = 0; j < queue_count; j++)
		{
			HRESULT hr = ID3D12Device_CreateCommandQueue(device_ptr->device, &desc, &IID_ID3D12CommandQueue, &queue.queue);
			assert(SUCCEEDED(hr));

			hr = ID3D12Device_CreateFence(device_ptr->device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, &queue.fence);
			assert(SUCCEEDED(hr));

			queue.event = CreateEventEx(NULL, FALSE, FALSE, EVENT_ALL_ACCESS);
			queue.wanted_value = 0;
			queue.type = desc.Type;

			OPAL_UNUSED(hr);
			queue_handles[j] = (Opal_Queue)opal_poolAddElement(&device_ptr->queues, &queue);
		}

		device_ptr->queue_handles[i] = queue_handles;
	}

	return OPAL_SUCCESS;
}
