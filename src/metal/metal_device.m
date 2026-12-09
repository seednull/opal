#include "metal_internal.h"
#include "common/intrinsics.h"

/*
 */
static Opal_Result metal_deviceMapBuffer(Opal_Device this, Opal_Buffer buffer, void **ptr);
static Opal_Result metal_deviceUnmapBuffer(Opal_Device this, Opal_Buffer buffer);
static Opal_Result metal_deviceFreeDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set);
static Opal_Result metal_deviceUpdateDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set, uint32_t num_entries, const Opal_DescriptorSetEntry *entries);
static Opal_Result metal_deviceDestroySwapchain(Opal_Device this, Opal_Swapchain swapchain);

/*
 */
static int metal_compareDescriptorBindings(const void *d0, const void *d1)
{
	uint32_t b0 = ((const Metal_DescriptorInfo *)d0)->binding;
	uint32_t b1 = ((const Metal_DescriptorInfo *)d1)->binding;

	return (b0 > b1) - (b0 < b1);
}

static Opal_Result metal_deviceAllocateMemory(Metal_Device *device_ptr, const Metal_AllocationDesc *desc, Metal_Allocation *allocation)
{
	assert(device_ptr);

	Metal_Allocator *allocator = &device_ptr->allocator;

	// resolve allocation type (suballocated or dedicated)
	uint32_t dedicated = (desc->hint == OPAL_ALLOCATION_HINT_PREFER_DEDICATED);
	const float heap_threshold = 0.7f;

	if (desc->hint == OPAL_ALLOCATION_HINT_AUTO)
	{
		uint32_t too_big_for_heap = desc->size > allocator->heap_size * heap_threshold;
		dedicated = too_big_for_heap;
	}

	if (desc->hint == OPAL_ALLOCATION_HINT_PREFER_HEAP)
	{
		uint32_t wont_fit_in_heap = desc->size > allocator->heap_size;
		dedicated = wont_fit_in_heap;
	}

	Opal_Result opal_result = OPAL_NO_MEMORY;

	if (dedicated == 0)
		opal_result = metal_allocatorAllocateMemory(device_ptr, desc, 0, allocation);

	if (opal_result == OPAL_NO_MEMORY)
		opal_result = metal_allocatorAllocateMemory(device_ptr, desc, 1, allocation);

	return opal_result;
}

static void metal_cmdGraphicsPassBarrier(Metal_Device *device_ptr, Metal_CommandBuffer *command_buffer_ptr, const Opal_PassBarriersDesc *barriers)
{
	assert(device_ptr);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->graphics_pass_encoder != nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(barriers);

	for (uint32_t i = 0; i < barriers->num_barriers; ++i)
	{
		const Opal_BarrierDesc *opal_barrier = &barriers->barriers[i];

		if (opal_barrier->fence == OPAL_NULL_HANDLE)
			continue;

		Metal_Fence *fence_ptr = (Metal_Fence *)opal_poolGetElement(&device_ptr->fences, (Opal_PoolHandle)opal_barrier->fence);
		assert(fence_ptr);

		switch (opal_barrier->fence_op)
		{
			case OPAL_FENCE_OP_BEGIN:
			{
				MTLRenderStages wait_stages = metal_helperToRenderStages(opal_barrier->wait_stages);
				assert(wait_stages != 0);
				[command_buffer_ptr->graphics_pass_encoder updateFence: fence_ptr->fence afterStages: wait_stages];
			}
			break;

			case OPAL_FENCE_OP_END:
			{
				MTLRenderStages block_stages = metal_helperToRenderStages(opal_barrier->block_stages);
				assert(block_stages != 0);
				[command_buffer_ptr->graphics_pass_encoder waitForFence: fence_ptr->fence beforeStages: block_stages];
			}
			break;
			default: assert(0); break;
		}
	}
}

static void metal_cmdComputePassBarrier(Metal_Device *device_ptr, Metal_CommandBuffer *command_buffer_ptr, const Opal_PassBarriersDesc *barriers)
{
	assert(device_ptr);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder != nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(barriers);

	for (uint32_t i = 0; i < barriers->num_barriers; ++i)
	{
		const Opal_BarrierDesc *opal_barrier = &barriers->barriers[i];

		if (opal_barrier->fence == OPAL_NULL_HANDLE)
			continue;

		Metal_Fence *fence_ptr = (Metal_Fence *)opal_poolGetElement(&device_ptr->fences, (Opal_PoolHandle)opal_barrier->fence);
		assert(fence_ptr);

		switch (opal_barrier->fence_op)
		{
			case OPAL_FENCE_OP_BEGIN:
			{
				assert(opal_barrier->wait_stages & OPAL_BARRIER_STAGE_COMPUTE);
				[command_buffer_ptr->compute_pass_encoder updateFence: fence_ptr->fence];
			}
			break;

			case OPAL_FENCE_OP_END:
			{
				assert(opal_barrier->block_stages & OPAL_BARRIER_STAGE_COMPUTE);
				[command_buffer_ptr->compute_pass_encoder waitForFence: fence_ptr->fence];
			}
			break;
			default: assert(0); break;
		}
	}
}

static void metal_cmdCopyPassBarrier(Metal_Device *device_ptr, Metal_CommandBuffer *command_buffer_ptr, const Opal_PassBarriersDesc *barriers)
{
	assert(device_ptr);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder != nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(barriers);

	for (uint32_t i = 0; i < barriers->num_barriers; ++i)
	{
		const Opal_BarrierDesc *opal_barrier = &barriers->barriers[i];

		if (opal_barrier->fence == OPAL_NULL_HANDLE)
			continue;

		Metal_Fence *fence_ptr = (Metal_Fence *)opal_poolGetElement(&device_ptr->fences, (Opal_PoolHandle)opal_barrier->fence);
		assert(fence_ptr);

		switch (opal_barrier->fence_op)
		{
			case OPAL_FENCE_OP_BEGIN:
			{
				assert(opal_barrier->wait_stages & OPAL_BARRIER_STAGE_COPY);
				[command_buffer_ptr->copy_pass_encoder updateFence: fence_ptr->fence];
			}
			break;

			case OPAL_FENCE_OP_END:
			{
				assert(opal_barrier->block_stages & OPAL_BARRIER_STAGE_COPY);
				[command_buffer_ptr->copy_pass_encoder waitForFence: fence_ptr->fence];
			}
			break;
			default: assert(0); break;
		}
	}
}

static void metal_cmdAccelerationStructurePassBarrier(Metal_Device *device_ptr, Metal_CommandBuffer *command_buffer_ptr, const Opal_PassBarriersDesc *barriers)
{
	assert(device_ptr);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder != nil);
	assert(barriers);

	for (uint32_t i = 0; i < barriers->num_barriers; ++i)
	{
		const Opal_BarrierDesc *opal_barrier = &barriers->barriers[i];

		if (opal_barrier->fence == OPAL_NULL_HANDLE)
			continue;

		Metal_Fence *fence_ptr = (Metal_Fence *)opal_poolGetElement(&device_ptr->fences, (Opal_PoolHandle)opal_barrier->fence);
		assert(fence_ptr);

		switch (opal_barrier->fence_op)
		{
			case OPAL_FENCE_OP_BEGIN:
			{
				assert(opal_barrier->wait_stages & OPAL_BARRIER_STAGE_ACCELERATION_STRUCTURE);
				[command_buffer_ptr->acceleration_structure_pass_encoder updateFence: fence_ptr->fence];
			}
			break;

			case OPAL_FENCE_OP_END:
			{
				assert(opal_barrier->block_stages & OPAL_BARRIER_STAGE_ACCELERATION_STRUCTURE);
				[command_buffer_ptr->acceleration_structure_pass_encoder waitForFence: fence_ptr->fence];
			}
			break;
			default: assert(0); break;
		}
	}
}

static Opal_Result metal_cmdSetDynamicDescriptorSet(Metal_Device *device_ptr, Metal_CommandBuffer *command_buffer_ptr, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets, int graphics)
{
	assert(device_ptr);
	assert(command_buffer_ptr);
	assert(descriptor_set);
	assert(num_dynamic_offsets == 0 || dynamic_offsets);

	Metal_PipelineLayout *pipeline_layout_ptr = (Metal_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)command_buffer_ptr->pipeline_layout);
	assert(pipeline_layout_ptr);

	Metal_DescriptorSet *descriptor_set_ptr = (Metal_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	Metal_DescriptorSetLayout *descriptor_set_layout_ptr = (Metal_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)descriptor_set_ptr->layout);
	assert(descriptor_set_layout_ptr);
	assert((descriptor_set_layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0);

	OPAL_UNUSED(num_dynamic_offsets);
	assert(num_dynamic_offsets == descriptor_set_layout_ptr->num_descriptors);

	for (uint32_t i = 0; i < descriptor_set_layout_ptr->num_descriptors; ++i)
	{
		const Metal_DescriptorInfo *info = &descriptor_set_layout_ptr->descriptors[i];
		const Opal_DescriptorSetEntry *entry = &descriptor_set_ptr->dynamic_entries[i];

		Opal_Buffer buffer = (info->opal_type == OPAL_DESCRIPTOR_TYPE_UNIFORM_BUFFER) ? entry->data.buffer_view.buffer : entry->data.storage_buffer_view.buffer;
		uint64_t buffer_offset = (info->opal_type == OPAL_DESCRIPTOR_TYPE_UNIFORM_BUFFER) ? entry->data.buffer_view.offset : entry->data.storage_buffer_view.offset;
		buffer_offset += dynamic_offsets[i];

		Metal_Buffer *buffer_ptr = (Metal_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer);
		assert(buffer_ptr);

		id<MTLBuffer> metal_buffer = buffer_ptr->buffer;
		uint32_t buffer_binding = pipeline_layout_ptr->num_layouts + i;

		if (graphics)
		{
			[command_buffer_ptr->graphics_pass_encoder setVertexBuffer: metal_buffer offset: buffer_offset atIndex: buffer_binding];
			[command_buffer_ptr->graphics_pass_encoder setFragmentBuffer: metal_buffer offset: buffer_offset atIndex: buffer_binding];
		}
		else
		{
			[command_buffer_ptr->compute_pass_encoder setBuffer: metal_buffer offset: buffer_offset atIndex: buffer_binding];
		}
	}

	return OPAL_SUCCESS;
}

/*
 */
static void metal_destroyQueue(Metal_Device *device_ptr, Metal_Queue *queue_ptr)
{
	assert(device_ptr);
	assert(queue_ptr);

	@autoreleasepool
	{
		[queue_ptr->queue removeResidencySet: device_ptr->allocator.residency_set];
		[queue_ptr->queue release];
	}
}

static void metal_destroySemaphore(Metal_Device *device_ptr, Metal_Semaphore *semaphore_ptr)
{
	assert(device_ptr);
	assert(semaphore_ptr);

	OPAL_UNUSED(device_ptr);

	@autoreleasepool
	{
		[semaphore_ptr->event release];
	}
}

static void metal_destroyFence(Metal_Device *device_ptr, Metal_Fence *fence_ptr)
{
	assert(device_ptr);
	assert(fence_ptr);

	OPAL_UNUSED(device_ptr);

	@autoreleasepool
	{
		[fence_ptr->fence release];
	}
}

static void metal_destroyBuffer(Metal_Device *device_ptr, Metal_Buffer *buffer_ptr)
{
	assert(device_ptr);
	assert(buffer_ptr);

	@autoreleasepool
	{
		[buffer_ptr->buffer release];
		metal_allocatorFreeMemory(device_ptr, buffer_ptr->allocation);
	}
}

static void metal_destroyTexture(Metal_Device *device_ptr, Metal_Texture *texture_ptr)
{
	assert(device_ptr);
	assert(texture_ptr);

	@autoreleasepool
	{
		[texture_ptr->texture release];
		metal_allocatorFreeMemory(device_ptr, texture_ptr->allocation);
	}
}

static void metal_destroyTextureView(Metal_Device *device_ptr, Metal_TextureView *texture_view_ptr)
{
	assert(device_ptr);
	assert(texture_view_ptr);

	OPAL_UNUSED(device_ptr);

	@autoreleasepool
	{
		[texture_view_ptr->texture_view release];
	}
}

static void metal_destroySampler(Metal_Device *device_ptr, Metal_Sampler *sampler_ptr)
{
	assert(device_ptr);
	assert(sampler_ptr);

	OPAL_UNUSED(device_ptr);

	@autoreleasepool
	{
		[sampler_ptr->sampler release];
	}
}

static void metal_destroyAccelerationStructure(Metal_Device *device_ptr, Metal_AccelerationStructure *acceleration_structure_ptr)
{
	assert(device_ptr);
	assert(acceleration_structure_ptr);

	@autoreleasepool
	{
		[acceleration_structure_ptr->acceleration_structure release];
		metal_allocatorFreeMemory(device_ptr, acceleration_structure_ptr->allocation);
	}
}

static void metal_destroyCommandAllocator(Metal_Device *device_ptr, Metal_CommandAllocator *command_allocator_ptr)
{
	assert(device_ptr);
	assert(command_allocator_ptr);

	OPAL_UNUSED(device_ptr);
	OPAL_UNUSED(command_allocator_ptr);
}

static void metal_destroyCommandBuffer(Metal_Device *device_ptr, Metal_CommandBuffer *command_buffer_ptr)
{
	assert(device_ptr);
	assert(command_buffer_ptr);

	OPAL_UNUSED(device_ptr);

	@autoreleasepool
	{
		[command_buffer_ptr->command_buffer release];
	}
}

static void metal_destroyShader(Metal_Device *device_ptr, Metal_Shader *shader_ptr)
{
	assert(device_ptr);
	assert(shader_ptr);

	OPAL_UNUSED(device_ptr);

	@autoreleasepool
	{
		[shader_ptr->library release];
	}
}

static void metal_destroyDescriptorHeap(Metal_Device *device_ptr, Metal_DescriptorHeap *descriptor_heap_ptr)
{
	assert(device_ptr);
	assert(descriptor_heap_ptr);

	opal_heapShutdown(&descriptor_heap_ptr->heap);

	@autoreleasepool
	{
		[descriptor_heap_ptr->buffer release];
		metal_allocatorFreeMemory(device_ptr, descriptor_heap_ptr->allocation);
	}
}

static void metal_destroyDescriptorSetLayout(Metal_Device *device_ptr, Metal_DescriptorSetLayout *descriptor_set_layout_ptr)
{
	assert(device_ptr);
	assert(descriptor_set_layout_ptr);

	OPAL_UNUSED(device_ptr);

	@autoreleasepool
	{
		[descriptor_set_layout_ptr->encoder release];
	}

	if (descriptor_set_layout_ptr->descriptors)
	{
		assert(descriptor_set_layout_ptr->num_descriptors > 0);
		free(descriptor_set_layout_ptr->descriptors);
	}

	descriptor_set_layout_ptr->descriptors = NULL;
	descriptor_set_layout_ptr->num_descriptors = 0;
}

static void metal_destroyDescriptorSet(Metal_Device *device_ptr, Metal_DescriptorSet *descriptor_set_ptr)
{
	assert(device_ptr);
	assert(descriptor_set_ptr);

	free(descriptor_set_ptr->dynamic_entries);
	descriptor_set_ptr->dynamic_entries = NULL;

	if (descriptor_set_ptr->allocation.metadata != OPAL_NODE_INDEX_NULL)
	{
		Metal_DescriptorHeap *descriptor_heap_ptr = (Metal_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)descriptor_set_ptr->heap);
		assert(descriptor_heap_ptr);

		Opal_Result opal_result = opal_heapFree(&descriptor_heap_ptr->heap, descriptor_set_ptr->allocation);
		assert(opal_result == OPAL_SUCCESS);
	}
}

static void metal_destroyPipelineLayout(Metal_Device *device_ptr, Metal_PipelineLayout *pipeline_layout_ptr)
{
	assert(device_ptr);
	assert(pipeline_layout_ptr);

	OPAL_UNUSED(device_ptr);

	if (pipeline_layout_ptr->layouts)
	{
		assert(pipeline_layout_ptr->num_layouts > 0);
		free(pipeline_layout_ptr->layouts);
	}

	pipeline_layout_ptr->layouts = NULL;
	pipeline_layout_ptr->num_layouts = 0;
	pipeline_layout_ptr->num_dynamic_descriptors = 0;
}

static void metal_destroyGraphicsPipeline(Metal_Device *device_ptr, Metal_GraphicsPipeline *pipeline_ptr)
{
	assert(device_ptr);
	assert(pipeline_ptr);

	OPAL_UNUSED(device_ptr);

	@autoreleasepool
	{
		if (pipeline_ptr->depth_stencil_state)
		{
			[pipeline_ptr->depth_stencil_state release];
			pipeline_ptr->depth_stencil_state = nil;
		}

		if (pipeline_ptr->pipeline)
		{
			[pipeline_ptr->pipeline release];
			pipeline_ptr->pipeline = nil;
		}
	}
}

static void metal_destroyComputePipeline(Metal_Device *device_ptr, Metal_ComputePipeline *pipeline_ptr)
{
	assert(device_ptr);
	assert(pipeline_ptr);

	OPAL_UNUSED(device_ptr);

	@autoreleasepool
	{
		if (pipeline_ptr->pipeline)
		{
			[pipeline_ptr->pipeline release];
			pipeline_ptr->pipeline = nil;
		}
	}
}

static void metal_destroySwapchain(Metal_Device *device_ptr, Metal_Swapchain *swapchain_ptr)
{
	assert(device_ptr);
	assert(swapchain_ptr);

	if (swapchain_ptr->current_texture != OPAL_NULL_HANDLE)
	{
		opal_poolRemoveElement(&device_ptr->textures, (Opal_PoolHandle)swapchain_ptr->current_texture);
		opal_poolRemoveElement(&device_ptr->texture_views, (Opal_PoolHandle)swapchain_ptr->current_texture_view);

		swapchain_ptr->current_texture = OPAL_NULL_HANDLE;
		swapchain_ptr->current_texture_view = OPAL_NULL_HANDLE;
	}

	@autoreleasepool
	{
		if (swapchain_ptr->current_drawable)
		{
			[swapchain_ptr->current_drawable release];
			swapchain_ptr->current_drawable = nil;
		}

		CGColorSpaceRelease(swapchain_ptr->colorspace);
	}
}

/*
 */
static Opal_Result metal_deviceGetInfo(Opal_Device this, Opal_DeviceInfo *info)
{
	assert(this);
	assert(info);

	Metal_Device *ptr = (Metal_Device *)this;
	return metal_helperFillDeviceInfo(ptr->device, info);
}

static Opal_Result metal_deviceGetQueue(Opal_Device this, Opal_DeviceEngineType engine_type, uint32_t index, Opal_Queue *queue)
{
	assert(this);
	assert(queue);
	assert(engine_type < OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX);

	Metal_Device *ptr = (Metal_Device *)this;
	uint32_t queue_count = ptr->device_engines_info.queue_counts[engine_type];

	if (index >= queue_count)
		return OPAL_INVALID_QUEUE_INDEX;

	Opal_Queue *queue_handles = ptr->queue_handles[engine_type];
	assert(queue_handles);

	*queue = queue_handles[index];
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceGetBufferTextureLayout(Opal_Device this, Opal_TextureFormat format, uint32_t plane, Opal_Extent3D size, uint32_t layer_count, Opal_BufferTextureLayout *layout)
{
	OPAL_UNUSED(this);
	assert(layout);
	assert(size.width > 0);
	assert(size.height > 0);
	assert(size.depth > 0);
	assert(layer_count > 0);
	assert(size.depth == 1 || layer_count == 1);

	Opal_FormatBlock block = opal_formatGetBlock(opal_formatToPlaneCopyFormat(format, plane));
	if (block.size == 0)
		return OPAL_TEXTURE_FORMAT_NOT_SUPPORTED;

	uint32_t num_columns = (size.width + block.width - 1) / block.width;
	uint32_t num_rows = (size.height + block.height - 1) / block.height;

	layout->offset_alignment = (block.size < 4) ? 4 : block.size;
	layout->row_size = num_columns * block.size;
	layout->num_rows = num_rows;
	layout->slice_size = (uint64_t)layout->row_size * num_rows;
	layout->size = layout->slice_size * size.depth * layer_count;

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceGetAccelerationStructurePrebuildInfo(Opal_Device this, const Opal_AccelerationStructureBuildDesc *desc, Opal_AccelerationStructurePrebuildInfo *info)
{
	assert(this);
	assert(desc);
	assert(info);

	Metal_Device *device_ptr = (Metal_Device *)this;
	id<MTLDevice> metal_device = device_ptr->device;

	MTLAccelerationStructureSizes sizes = {0};
	@autoreleasepool
	{
		MTLAccelerationStructureDescriptor *build_info = NULL;

		if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL)
		{
			uint32_t num_entries = desc->input.bottom_level.num_geometries;
			MTLPrimitiveAccelerationStructureDescriptor *blas_desc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];

			NSMutableArray<MTLAccelerationStructureGeometryDescriptor*>* geometries = [NSMutableArray arrayWithCapacity: num_entries];

			for (uint32_t i = 0; i < num_entries; ++i)
			{
				const Opal_AccelerationStructureGeometry *opal_geometry = &desc->input.bottom_level.geometries[i];

				bool opaque =  (opal_geometry->flags & OPAL_ACCELERATION_STRUCTURE_GEOMETRY_FLAGS_OPAQUE) != 0;
				bool allowDuplicateIntersections = (opal_geometry->flags & OPAL_ACCELERATION_STRUCTURE_GEOMETRY_FLAGS_NO_DUPLICATE_ANYHIT) == 0;

				if (opal_geometry->type == OPAL_ACCELERATION_STRUCTURE_GEOMETRY_TYPE_TRIANGLES)
				{
					const Opal_AccelerationStructureGeometryDataTriangles *opal_triangles = &opal_geometry->data.triangles;
					MTLAccelerationStructureTriangleGeometryDescriptor *triangles = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];

					triangles.opaque = opaque;
					triangles.allowDuplicateIntersectionFunctionInvocation = allowDuplicateIntersections;

					triangles.vertexFormat = metal_helperToAttributeFormat(opal_triangles->vertex_format);
					triangles.vertexStride = opal_triangles->vertex_stride;
					triangles.indexType = metal_helperToIndexType(opal_triangles->index_format);

					triangles.triangleCount = opal_triangles->num_vertices / 3;

					if (opal_triangles->index_buffer.buffer != OPAL_NULL_HANDLE)
						triangles.triangleCount = opal_triangles->num_indices / 3;

					[geometries addObject: triangles];
				}
				else if (opal_geometry->type == OPAL_ACCELERATION_STRUCTURE_GEOMETRY_TYPE_AABBS)
				{
					const Opal_AccelerationStructureGeometryDataAABBs *opal_aabbs = &opal_geometry->data.aabbs;
					MTLAccelerationStructureBoundingBoxGeometryDescriptor *aabbs = [MTLAccelerationStructureBoundingBoxGeometryDescriptor descriptor];

					aabbs.opaque = opaque;
					aabbs.allowDuplicateIntersectionFunctionInvocation = allowDuplicateIntersections;

					aabbs.boundingBoxStride = opal_aabbs->stride;
					aabbs.boundingBoxCount = opal_aabbs->num_entries;

					[geometries addObject: aabbs];
				}
				else
					assert(0);
			}

			blas_desc.geometryDescriptors = geometries;
			build_info = blas_desc;
		}
		else if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL)
		{
			const Opal_AccelerationStructureBuildInputTopLevel *input = &desc->input.top_level;

			MTLInstanceAccelerationStructureDescriptor *tlas_desc = [MTLInstanceAccelerationStructureDescriptor descriptor];
			tlas_desc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
			tlas_desc.instanceDescriptorStride = sizeof(MTLIndirectAccelerationStructureInstanceDescriptor);
			tlas_desc.instanceCount = input->num_instances;

			build_info = tlas_desc;
		}

		assert(build_info);
		sizes = [metal_device accelerationStructureSizesWithDescriptor: build_info];
	}

	info->acceleration_structure_size = sizes.accelerationStructureSize;
	info->build_scratch_size = sizes.buildScratchBufferSize;
	info->update_scratch_size = sizes.refitScratchBufferSize;
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceGetSupportedSurfaceFormats(Opal_Device this, Opal_Surface surface, uint32_t *num_formats, Opal_SurfaceFormat *formats)
{
	assert(this);
	assert(surface);
	assert(num_formats);

	static Opal_SurfaceFormat allowed_formats[] =
	{
		OPAL_TEXTURE_FORMAT_BGRA8_UNORM, OPAL_COLOR_SPACE_SRGB,
		OPAL_TEXTURE_FORMAT_BGRA8_UNORM_SRGB, OPAL_COLOR_SPACE_SRGB,
		// TODO: add rgb10a2 + hdr10 support
	};
	static uint32_t num_allowed_formats = sizeof(allowed_formats) / sizeof(Opal_SurfaceFormat);

	*num_formats = num_allowed_formats;

	if (formats)
		memcpy(formats, &allowed_formats, sizeof(Opal_SurfaceFormat) * num_allowed_formats);

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceGetSupportedPresentModes(Opal_Device this, Opal_Surface surface, uint32_t *num_present_modes, Opal_PresentMode *present_modes)
{
	assert(this);
	assert(surface);
	assert(num_present_modes);

	static Opal_PresentMode allowed_present_modes[] =
	{
		OPAL_PRESENT_MODE_FIFO,
		OPAL_PRESENT_MODE_IMMEDIATE,
	};
	static uint32_t num_allowed_present_modes = sizeof(allowed_present_modes) / sizeof(Opal_PresentMode);

	*num_present_modes = num_allowed_present_modes;

	if (present_modes)
		memcpy(present_modes, &allowed_present_modes, sizeof(Opal_PresentMode) * num_allowed_present_modes);

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceGetPreferredSurfaceFormat(Opal_Device this, Opal_Surface surface, Opal_SurfaceFormat *format)
{
	assert(this);
	assert(surface);
	assert(format);

	Metal_Device *device_ptr = (Metal_Device *)this;

	uint32_t num_formats = 0;
	metal_deviceGetSupportedSurfaceFormats(this, surface, &num_formats, NULL);

	if (num_formats == 0)
		return OPAL_SURFACE_NOT_DRAWABLE;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(Opal_SurfaceFormat) * num_formats);
	Opal_SurfaceFormat *formats = (Opal_SurfaceFormat *)(device_ptr->bump.data);

	metal_deviceGetSupportedSurfaceFormats(this, surface, &num_formats, formats);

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

static Opal_Result metal_deviceGetPreferredSurfacePresentMode(Opal_Device this, Opal_Surface surface, Opal_PresentMode *present_mode)
{
	assert(this);
	assert(surface);
	assert(present_mode);

	Metal_Device *device_ptr = (Metal_Device *)this;

	uint32_t num_present_modes = 0;
	metal_deviceGetSupportedPresentModes(this, surface, &num_present_modes, NULL);

	if (num_present_modes == 0)
		return OPAL_SURFACE_NOT_PRESENTABLE;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(Opal_PresentMode) * num_present_modes);
	Opal_PresentMode *present_modes = (Opal_PresentMode *)(device_ptr->bump.data);

	metal_deviceGetSupportedPresentModes(this, surface, &num_present_modes, present_modes);

	Opal_PresentMode optimal_present_mode = OPAL_PRESENT_MODE_FIFO;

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

static Opal_Result metal_deviceCreateSemaphore(Opal_Device this, const Opal_SemaphoreDesc *desc, Opal_Semaphore *semaphore)
{
	assert(this);
	assert(desc);
	assert(semaphore);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	id<MTLDevice> metal_device = device_ptr->device;

	id<MTLEvent> metal_event = nil;
	id<MTLSharedEvent> metal_shared_event = nil;

	@autoreleasepool
	{
		if (desc->flags & OPAL_SEMAPHORE_CREATION_FLAGS_HOST_OPERATIONS)
		{
			metal_shared_event = [[device_ptr->device newSharedEvent] autorelease];
			metal_event = metal_shared_event;
		}
		else
			metal_event = [[device_ptr->device newEvent] autorelease];

		if (!metal_event)
			return OPAL_METAL_ERROR;

		if (desc->initial_value != 0)
		{
			id<MTLCommandQueue> metal_queue = [[device_ptr->device newCommandQueue] autorelease];
			if (!metal_queue)
				return OPAL_METAL_ERROR;

			id<MTLCommandBuffer> metal_command_buffer = [metal_queue commandBufferWithUnretainedReferences];
			if (!metal_command_buffer)
				return OPAL_METAL_ERROR;

			[metal_command_buffer encodeSignalEvent: metal_event value: desc->initial_value];

			if (device_ptr->loss_token.cancelled)
				return OPAL_DEVICE_LOST;

			[metal_command_buffer addCompletedHandler: device_ptr->device_lost_handler];
			[metal_command_buffer commit];
			[metal_command_buffer waitUntilCompleted];

			if (device_ptr->loss_token.cancelled)
				return OPAL_DEVICE_LOST;

			if (metal_command_buffer.status != MTLCommandBufferStatusCompleted)
				return OPAL_METAL_ERROR;
		}

		[metal_event retain];
	}

	// create opal struct
	Metal_Semaphore result = {0};
	result.event = metal_event;
	result.shared_event = metal_shared_event;

	*semaphore = (Opal_Semaphore)opal_poolAddElement(&device_ptr->semaphores, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateFence(Opal_Device this, Opal_Fence *fence)
{
	assert(this);
	assert(fence);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	id<MTLDevice> metal_device = device_ptr->device;

	id<MTLFence> metal_fence = nil;

	@autoreleasepool
	{
		metal_fence = [device_ptr->device newFence];

		if (!metal_fence)
			return OPAL_METAL_ERROR;

		[metal_fence retain];
	}

	// create opal struct
	Metal_Fence result = {0};
	result.fence = metal_fence;

	*fence = (Opal_Fence)opal_poolAddElement(&device_ptr->fences, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateBuffer(Opal_Device this, const Opal_BufferDesc *desc, Opal_Buffer *buffer)
{
	assert(this);
	assert(desc);
	assert(buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	id<MTLDevice> metal_device = device_ptr->device;

	id<MTLBuffer> metal_buffer = nil;
	Metal_Allocation allocation = {0};

	@autoreleasepool
	{
		// fill buffer info
		MTLResourceOptions options = 0;
		switch (desc->memory_type)
		{
			case OPAL_ALLOCATION_MEMORY_TYPE_DEVICE_LOCAL: options = MTLResourceStorageModePrivate | MTLResourceCPUCacheModeDefaultCache; break;
			case OPAL_ALLOCATION_MEMORY_TYPE_STREAM: options = MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined; break;
			case OPAL_ALLOCATION_MEMORY_TYPE_UPLOAD: options = MTLResourceStorageModeShared | MTLResourceCPUCacheModeDefaultCache; break;
			case OPAL_ALLOCATION_MEMORY_TYPE_READBACK: options = MTLResourceStorageModeShared | MTLResourceCPUCacheModeDefaultCache; break;

			default: assert(0); return OPAL_METAL_ERROR;
		}

		MTLSizeAndAlign allocation_info = [metal_device heapBufferSizeAndAlignWithLength: desc->size options: options];

		// fill allocation info
		Metal_AllocationDesc allocation_desc = {0};
		allocation_desc.size = allocation_info.size;
		allocation_desc.alignment = allocation_info.align;
		allocation_desc.allocation_type = desc->memory_type;
		allocation_desc.hint = desc->hint;

		Opal_Result opal_result = metal_deviceAllocateMemory(device_ptr, &allocation_desc, &allocation);
		if (opal_result != OPAL_SUCCESS)
			return opal_result;

		assert(allocation.offset % allocation_info.align == 0);

		metal_buffer = [allocation.memory newBufferWithLength: allocation_desc.size options: options offset: allocation.offset];
		if (!metal_buffer)
		{
			metal_allocatorFreeMemory(device_ptr, allocation);
			return OPAL_METAL_ERROR;
		}

		[metal_buffer retain];
	}

	// create opal struct
	Metal_Buffer result = {0};
	result.buffer = metal_buffer;
	result.allocation = allocation;

	*buffer = (Opal_Buffer)opal_poolAddElement(&device_ptr->buffers, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateTexture(Opal_Device this, const Opal_TextureDesc *desc, Opal_Texture *texture)
{
	assert(this);
	assert(desc);
	assert(texture);
	assert(desc->type != OPAL_TEXTURE_TYPE_3D || desc->layer_count == 1);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	id<MTLDevice> metal_device = device_ptr->device;

	id<MTLTexture> metal_texture = nil;
	Metal_Allocation allocation = {0};
	MTLPixelFormat metal_format = metal_helperToPixelFormat(desc->format);

	@autoreleasepool
	{
		// fill texture info
		MTLTextureDescriptor *info = [[MTLTextureDescriptor alloc] init];

		info.textureType = metal_helperToTextureType(desc->type, desc->samples);
		info.pixelFormat = metal_format;
		info.width = desc->width;
		info.height = desc->height;
		info.depth = desc->depth;
		info.mipmapLevelCount = desc->mip_count;
		info.sampleCount = metal_helperToSampleCount(desc->samples);
		info.arrayLength = desc->layer_count;
		info.resourceOptions = MTLResourceStorageModePrivate | MTLResourceCPUCacheModeDefaultCache;
		info.usage = metal_helperToTextureUsage(desc->format, desc->usage);

		MTLSizeAndAlign allocation_info = [metal_device heapTextureSizeAndAlignWithDescriptor: info];

		// fill allocation info
		Metal_AllocationDesc allocation_desc = {0};
		allocation_desc.size = allocation_info.size;
		allocation_desc.alignment = allocation_info.align;
		allocation_desc.allocation_type = OPAL_ALLOCATION_MEMORY_TYPE_DEVICE_LOCAL;
		allocation_desc.hint = desc->hint;

		Opal_Result opal_result = metal_deviceAllocateMemory(device_ptr, &allocation_desc, &allocation);
		if (opal_result != OPAL_SUCCESS)
			return opal_result;

		assert(allocation.offset % allocation_info.align == 0);

		metal_texture = [allocation.memory newTextureWithDescriptor: info offset: allocation.offset];

		if (!metal_texture)
		{
			metal_allocatorFreeMemory(device_ptr, allocation);
			return OPAL_METAL_ERROR;
		}

		[metal_texture retain];
	}

	// create opal struct
	Metal_Texture result = {0};
	result.texture = metal_texture;
	result.format = metal_format;
	result.opal_format = desc->format;
	result.samples = desc->samples;
	result.layer_count = desc->layer_count;
	result.allocation = allocation;
	result.swapchain_texture = 0;

	*texture = (Opal_Texture)opal_poolAddElement(&device_ptr->textures, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateTextureView(Opal_Device this, const Opal_TextureViewDesc *desc, Opal_TextureView *texture_view)
{
	assert(this);
	assert(desc);
	assert(texture_view);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	id<MTLDevice> metal_device = device_ptr->device;

	Metal_Texture *texture_ptr = (Metal_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)desc->texture);
	assert(texture_ptr);
	assert(texture_ptr->swapchain_texture == 0);

	MTLPixelFormat view_format = metal_helperToPlanePixelFormat(texture_ptr->opal_format, desc->base_plane, desc->plane_count);
	id<MTLTexture> metal_texture_view = nil;
	
	@autoreleasepool
	{
		metal_texture_view = [texture_ptr->texture
			newTextureViewWithPixelFormat: view_format
			textureType: metal_helperToTextureViewType(desc->type, texture_ptr->samples)
			levels: NSMakeRange(desc->base_mip, desc->mip_count)
			slices: NSMakeRange(desc->base_layer, desc->layer_count)
		];

		if (!metal_texture_view)
			return OPAL_METAL_ERROR;

		[metal_texture_view retain];
	}

	Metal_TextureView result = {0};
	result.texture_view = metal_texture_view;
	result.layer_count = desc->layer_count;
	result.plane_count = desc->plane_count;
	result.opal_format = texture_ptr->opal_format;
	result.swapchain_texture = 0;

	*texture_view = (Opal_TextureView)opal_poolAddElement(&device_ptr->texture_views, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateSampler(Opal_Device this, const Opal_SamplerDesc *desc, Opal_Sampler *sampler)
{
	assert(this);
	assert(desc);
	assert(sampler);
	assert(desc->max_anisotropy >= 1 && desc->max_anisotropy <= 16);
	assert(desc->max_anisotropy == 1 || (desc->min_filter == OPAL_SAMPLER_FILTER_MODE_LINEAR && desc->mag_filter == OPAL_SAMPLER_FILTER_MODE_LINEAR && desc->mip_filter == OPAL_SAMPLER_FILTER_MODE_LINEAR));

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	id<MTLDevice> metal_device = device_ptr->device;

	id<MTLSamplerState> metal_sampler = nil;

	@autoreleasepool
	{
		// fill sampler info
		MTLSamplerDescriptor *info = [[MTLSamplerDescriptor alloc] init];

		info.rAddressMode = metal_helperToSamplerAddressMode(desc->address_mode_u);
		info.sAddressMode = metal_helperToSamplerAddressMode(desc->address_mode_v);
		info.tAddressMode = metal_helperToSamplerAddressMode(desc->address_mode_w);
		info.minFilter = metal_helperToSamplerMinMagFilter(desc->min_filter);
		info.magFilter = metal_helperToSamplerMinMagFilter(desc->mag_filter);
		info.mipFilter = metal_helperToSamplerMipFilter(desc->mip_filter);
		info.lodMinClamp = desc->min_lod;
		info.lodMaxClamp = desc->max_lod;
		info.maxAnisotropy = desc->max_anisotropy;
		info.compareFunction = metal_helperToCompareFunction(desc->compare_op);
		info.supportArgumentBuffers = true;

		metal_sampler = [metal_device newSamplerStateWithDescriptor: info];

		if (!metal_sampler)
			return OPAL_METAL_ERROR;

		[metal_sampler retain];
	}

	// create opal struct
	Metal_Sampler result = {0};
	result.sampler = metal_sampler;

	*sampler = (Opal_Texture)opal_poolAddElement(&device_ptr->samplers, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateAccelerationStructure(Opal_Device this, const Opal_AccelerationStructureDesc *desc, Opal_AccelerationStructure *acceleration_structure)
{
	assert(this);
	assert(desc);
	assert(acceleration_structure);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	id<MTLDevice> metal_device = device_ptr->device;

	id<MTLAccelerationStructure> metal_acceleration_structure = nil;
	Metal_Allocation allocation = {0};

	@autoreleasepool
	{
		MTLSizeAndAlign allocation_info = [metal_device heapAccelerationStructureSizeAndAlignWithSize: desc->size];

		// fill allocation info
		Metal_AllocationDesc allocation_desc = {0};
		allocation_desc.size = allocation_info.size;
		allocation_desc.alignment = allocation_info.align;
		allocation_desc.allocation_type = OPAL_ALLOCATION_MEMORY_TYPE_DEVICE_LOCAL;
		allocation_desc.hint = OPAL_ALLOCATION_HINT_AUTO;

		Opal_Result opal_result = metal_deviceAllocateMemory(device_ptr, &allocation_desc, &allocation);
		if (opal_result != OPAL_SUCCESS)
			return opal_result;

		assert(allocation.offset % allocation_info.align == 0);

		metal_acceleration_structure = [allocation.memory newAccelerationStructureWithSize: allocation_info.size offset: allocation.offset];

		if (!metal_acceleration_structure)
		{
			metal_allocatorFreeMemory(device_ptr, allocation);
			return OPAL_METAL_ERROR;
		}

		[metal_acceleration_structure retain];
	}

	// create opal struct
	Metal_AccelerationStructure result = {0};
	result.acceleration_structure = metal_acceleration_structure;
	result.allocation = allocation;

	*acceleration_structure = (Opal_Texture)opal_poolAddElement(&device_ptr->acceleration_structures, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateShaderBindingTable(Opal_Device this, Opal_RaytracePipeline pipeline, Opal_ShaderBindingTable *shader_binding_table)
{
	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	OPAL_UNUSED(pipeline);
	OPAL_UNUSED(shader_binding_table);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCreateCommandAllocator(Opal_Device this, Opal_Queue queue, Opal_CommandAllocator *command_allocator)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(queue);
	OPAL_UNUSED(command_allocator);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_Queue *queue_ptr = (Metal_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)queue);
	assert(queue_ptr);

	OPAL_UNUSED(queue_ptr);

	Metal_CommandAllocator result = {0};
	result.queue = queue;
	
	*command_allocator = (Opal_CommandAllocator)opal_poolAddElement(&device_ptr->command_allocators, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateCommandBuffer(Opal_Device this, Opal_CommandAllocator command_allocator, Opal_CommandBuffer *command_buffer)
{
	assert(this);
	assert(command_allocator);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_CommandAllocator *command_allocator_ptr = (Metal_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, (Opal_PoolHandle)command_allocator);
	assert(command_allocator_ptr);

	Metal_Queue *queue_ptr = (Metal_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)command_allocator_ptr->queue);
	assert(queue_ptr);

	command_allocator_ptr->command_buffer_usage++;

	Metal_CommandBuffer result = {0};
	result.queue = command_allocator_ptr->queue;
	result.command_allocator = command_allocator;

	*command_buffer = (Opal_CommandBuffer)opal_poolAddElement(&device_ptr->command_buffers, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateShader(Opal_Device this, const Opal_ShaderDesc *desc, Opal_Shader *shader)
{
	assert(this);
	assert(desc);
	assert(shader);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	id<MTLLibrary> metal_library = nil;

	@autoreleasepool
	{
		dispatch_data_t data = dispatch_data_create(desc->data, desc->size, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
		assert(data);

		NSError *error = nil;
		metal_library = [device_ptr->device newLibraryWithData: data error: &error];

		if (!metal_library)
			return OPAL_METAL_ERROR;

		assert(error == nil);
		[metal_library retain];
	}

	Metal_Shader result = {0};
	result.library = metal_library;

	*shader = (Opal_Shader)opal_poolAddElement(&device_ptr->shaders, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateDescriptorHeap(Opal_Device this, const Opal_DescriptorHeapDesc *desc, Opal_DescriptorHeap *descriptor_heap)
{
	assert(this);
	assert(desc);
	assert(descriptor_heap);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	id<MTLBuffer> metal_buffer = nil;
	Metal_Allocation allocation = {0};
	MTLSizeAndAlign allocation_info = {0};

	// TODO: check if there's a better estimation, i.e. maybe it's possible to calculate descriptor set overhead (MoltenVK does that)
	uint32_t num_descriptors = desc->num_resource_descriptors + desc->num_sampler_descriptors;

	allocation_info.align = 256;
	allocation_info.size = num_descriptors * allocation_info.align;

	@autoreleasepool
	{
		// fill allocation info
		Metal_AllocationDesc allocation_desc = {0};
		allocation_desc.size = allocation_info.size;
		allocation_desc.alignment = allocation_info.align;
		allocation_desc.allocation_type = OPAL_ALLOCATION_MEMORY_TYPE_UPLOAD;
		allocation_desc.hint = OPAL_ALLOCATION_HINT_AUTO;

		Opal_Result opal_result = metal_deviceAllocateMemory(device_ptr, &allocation_desc, &allocation);
		if (opal_result != OPAL_SUCCESS)
			return opal_result;

		assert(allocation.offset % allocation_info.align == 0);

		MTLResourceOptions options = MTLResourceStorageModeShared | MTLResourceCPUCacheModeDefaultCache;

		metal_buffer = [allocation.memory newBufferWithLength: allocation_desc.size options: options offset: allocation.offset];
		if (!metal_buffer)
		{
			metal_allocatorFreeMemory(device_ptr, allocation);
			return OPAL_METAL_ERROR;
		}

		[metal_buffer retain];
	}

	// create opal struct
	Metal_DescriptorHeap result = {0};
	result.buffer = metal_buffer;
	result.allocation = allocation;

	uint32_t num_blocks = (uint32_t)(allocation_info.size / allocation_info.align);
	Opal_Result opal_result = opal_heapInitialize(&result.heap, num_blocks, num_blocks);
	assert(opal_result == OPAL_SUCCESS);

	*descriptor_heap = (Opal_Buffer)opal_poolAddElement(&device_ptr->descriptor_heaps, &result);
	return opal_result;
}

static Opal_Result metal_deviceCreateDescriptorSetLayout(Opal_Device this, const Opal_DescriptorSetLayoutDesc *desc, Opal_DescriptorSetLayout *descriptor_set_layout)
{
	assert(this);
	assert(desc);
	assert(desc->num_entries > 0);
	assert(desc->entries);
	assert(descriptor_set_layout);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	id<MTLDevice> metal_device = device_ptr->device;

	uint32_t num_entries = desc->num_entries;
	const Opal_DescriptorSetLayoutEntry *entries = desc->entries;

	uint32_t dynamic = (desc->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0;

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

		if (num_uniform_buffers > device_ptr->max_dynamic_uniform_buffers || num_storage_buffers > device_ptr->max_dynamic_storage_buffers)
			return OPAL_NOT_SUPPORTED;
	}

	Metal_DescriptorInfo *metal_entries = (Metal_DescriptorInfo *)malloc(sizeof(Metal_DescriptorInfo) * num_entries);
	memset(metal_entries, 0, sizeof(Metal_DescriptorInfo) * num_entries);

	for (uint32_t i = 0; i < num_entries; ++i)
	{
		const Opal_DescriptorSetLayoutEntry *entry = &entries[i];
		Metal_DescriptorInfo *metal_entry = &metal_entries[i];

		metal_entry->binding = entry->binding;
		metal_entry->opal_type = entry->type;
		metal_entry->api_type = metal_helperToArgumentDataType(entry->type);

		assert(metal_entry->api_type != MTLDataTypeTexture || entry->texture_format != OPAL_TEXTURE_FORMAT_UNDEFINED);
	}

	qsort(metal_entries, num_entries, sizeof(Metal_DescriptorInfo), metal_compareDescriptorBindings);

	id<MTLArgumentEncoder> metal_encoder = nil;
	uint32_t num_blocks = 0;

	if (!dynamic)
	{
		@autoreleasepool
		{
			NSMutableArray<MTLArgumentDescriptor*>* args = [NSMutableArray arrayWithCapacity: num_entries];

			for (uint32_t i = 0; i < num_entries; ++i)
			{
				MTLArgumentDescriptor *arg = [MTLArgumentDescriptor argumentDescriptor];
				arg.dataType = metal_entries[i].api_type;
				arg.access = MTLBindingAccessReadWrite;
				arg.index = metal_entries[i].binding;
				arg.arrayLength = 1;
				arg.textureType = MTLTextureTypeCubeArray;

				[args addObject: arg];
			}

			metal_encoder = [metal_device newArgumentEncoderWithArguments: args];

			if (metal_encoder == nil)
			{
				free(metal_entries);
				return OPAL_METAL_ERROR;
			}

			num_blocks = alignUpul(metal_encoder.encodedLength, 256) / 256;
		}
	}

	Metal_DescriptorSetLayout result = {0};
	result.encoder = metal_encoder;
	result.num_blocks = num_blocks;
	result.num_descriptors = num_entries;
	result.flags = desc->flags;
	result.descriptors = metal_entries;

	*descriptor_set_layout = (Opal_DescriptorSetLayout)opal_poolAddElement(&device_ptr->descriptor_set_layouts, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreatePipelineLayout(Opal_Device this, const Opal_PipelineLayoutDesc *desc, Opal_PipelineLayout *pipeline_layout)
{
	assert(this);
	assert(desc);
	assert(desc->num_descriptor_set_layouts == 0 || desc->descriptor_set_layouts);
	assert(pipeline_layout);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_PipelineLayout result = {0};

	for (uint32_t i = 0; i < desc->num_descriptor_set_layouts; ++i)
	{
		const Metal_DescriptorSetLayout *layout_ptr = (const Metal_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)desc->descriptor_set_layouts[i]);
		assert(layout_ptr);
		assert((layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) == 0);

		OPAL_UNUSED(layout_ptr);
	}

	if (desc->dynamic_descriptor_set_layout != OPAL_NULL_HANDLE)
	{
		const Metal_DescriptorSetLayout *layout_ptr = (const Metal_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)desc->dynamic_descriptor_set_layout);
		assert(layout_ptr);
		assert((layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0);

		result.num_dynamic_descriptors = layout_ptr->num_descriptors;
	}

	if (desc->num_descriptor_set_layouts > 0)
	{
		result.num_layouts = desc->num_descriptor_set_layouts;
		result.layouts = (Opal_DescriptorSetLayout *)malloc(sizeof(Opal_DescriptorSetLayout) * result.num_layouts);
		memcpy(result.layouts, desc->descriptor_set_layouts, sizeof(Opal_DescriptorSetLayout) * result.num_layouts);
	}

	result.vertex_binding_offset = result.num_layouts + result.num_dynamic_descriptors;

	*pipeline_layout = (Opal_PipelineLayout)opal_poolAddElement(&device_ptr->pipeline_layouts, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateGraphicsPipeline(Opal_Device this, const Opal_GraphicsPipelineDesc *desc, Opal_GraphicsPipeline *pipeline)
{
	assert(this);
	assert(desc);
	assert(pipeline);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_PipelineLayout *pipeline_layout_ptr = (Metal_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)desc->pipeline_layout);
	assert(pipeline_layout_ptr);

	id<MTLRenderPipelineState> metal_render_pipeline = nil;
	id<MTLDepthStencilState> metal_depth_stencil_state = nil;

	@autoreleasepool
	{
		MTLRenderPipelineDescriptor *info = [[MTLRenderPipelineDescriptor alloc] init];

		// shaders

		// TODO: use tessellation_control shader as post-tessellation vertex function

		Opal_Shader opal_shaders[2] =
		{
			desc->vertex_function.shader,
			desc->fragment_function.shader,
		};

		NSString *opal_names[2] =
		{
			[NSString stringWithUTF8String: desc->vertex_function.name],
			[NSString stringWithUTF8String: desc->fragment_function.name],
		};

		id<MTLFunction> metal_shader_functions[2] =
		{
			nil,
			nil,
		};
		
		for (uint32_t i = 0; i < 2; ++i)
		{
			Metal_Shader *shader_ptr = (Metal_Shader *)opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)opal_shaders[i]);
			if (shader_ptr == NULL)
				continue;

			metal_shader_functions[i] = [shader_ptr->library newFunctionWithName: opal_names[i]];
		}

		info.vertexFunction = metal_shader_functions[0];
		info.fragmentFunction = metal_shader_functions[1];

		// vertex input
		MTLVertexDescriptor *vertex_info = [MTLVertexDescriptor new];

		uint32_t num_attributes = 0;
		for (uint32_t i = 0; i < desc->num_vertex_streams; ++i)
		{
			const Opal_VertexStream *vertex_stream = &desc->vertex_streams[i];

			uint32_t buffer_index = pipeline_layout_ptr->vertex_binding_offset + i;
			vertex_info.layouts[buffer_index].stride = vertex_stream->stride;
			vertex_info.layouts[buffer_index].stepRate = 1;
			vertex_info.layouts[buffer_index].stepFunction = metal_helperToVertexStepFunction(vertex_stream->rate);

			for (uint32_t j = 0; j < vertex_stream->num_vertex_attributes; ++j)
			{
				const Opal_VertexAttribute *vertex_attribute = &vertex_stream->attributes[j];

				vertex_info.attributes[num_attributes].format = metal_helperToVertexFormat(vertex_attribute->format);
				vertex_info.attributes[num_attributes].offset = vertex_attribute->offset;
				vertex_info.attributes[num_attributes].bufferIndex = buffer_index;
				num_attributes++;
			}
		}

		info.vertexDescriptor = vertex_info;

		// color attachments
		for (uint32_t i = 0; i < desc->num_color_attachments; ++i)
		{
			const Opal_BlendState *opal_blend_state = &desc->color_blend_states[i];

			info.colorAttachments[i].pixelFormat = metal_helperToPixelFormat(desc->color_attachment_formats[i]);
			info.colorAttachments[i].blendingEnabled = opal_blend_state->enable;
			info.colorAttachments[i].sourceRGBBlendFactor = metal_helperToBlendFactor(opal_blend_state->src_color);
			info.colorAttachments[i].destinationRGBBlendFactor = metal_helperToBlendFactor(opal_blend_state->dst_color);
			info.colorAttachments[i].rgbBlendOperation = metal_helperToBlendOperation(opal_blend_state->color_op);
			info.colorAttachments[i].sourceAlphaBlendFactor = metal_helperToBlendFactor(opal_blend_state->src_alpha);
			info.colorAttachments[i].destinationAlphaBlendFactor = metal_helperToBlendFactor(opal_blend_state->dst_alpha);
			info.colorAttachments[i].alphaBlendOperation = metal_helperToBlendOperation(opal_blend_state->alpha_op);
		}

		// depthstencil attachment
		if (desc->depth_stencil_attachment_format)
		{
			MTLPixelFormat format = metal_helperToPixelFormat(*desc->depth_stencil_attachment_format);

			info.depthAttachmentPixelFormat = format;
			info.stencilAttachmentPixelFormat = format;
		}

		// rasterization state
		info.inputPrimitiveTopology = metal_helperToPrimitiveTopologyClass(desc->primitive_type);
		info.rasterSampleCount = metal_helperToSampleCount(desc->rasterization_samples);

		NSError *error = nil;
		metal_render_pipeline = [device_ptr->device newRenderPipelineStateWithDescriptor: info error: &error];

		for (uint32_t i = 0; i < 2; ++i)
			[metal_shader_functions[i] release];

		if (!metal_render_pipeline)
			return OPAL_METAL_ERROR;

		MTLDepthStencilDescriptor *depth_stencil_info = [MTLDepthStencilDescriptor new];;
		assert(depth_stencil_info);
		
		if (desc->depth_enable)
		{
			depth_stencil_info.depthWriteEnabled = desc->depth_write;
			depth_stencil_info.depthCompareFunction = metal_helperToCompareFunction(desc->depth_compare_op);
		}

		MTLStencilDescriptor *stencil_front = nil;
		MTLStencilDescriptor *stencil_back = nil;

		if (desc->stencil_enable)
		{
			stencil_front = [MTLStencilDescriptor new];
			assert(stencil_front);

			stencil_front.depthStencilPassOperation = metal_helperToStencilOperation(desc->stencil_front.pass_op);
			stencil_front.depthFailureOperation = metal_helperToStencilOperation(desc->stencil_front.depth_fail_op);
			stencil_front.stencilFailureOperation = metal_helperToStencilOperation(desc->stencil_front.fail_op);
			stencil_front.stencilCompareFunction = metal_helperToCompareFunction(desc->stencil_front.compare_op);
			stencil_front.readMask = desc->stencil_read_mask;
			stencil_front.writeMask = desc->stencil_write_mask;

			depth_stencil_info.frontFaceStencil = stencil_front;

			stencil_back = [MTLStencilDescriptor new];
			assert(stencil_back);

			stencil_back.depthStencilPassOperation = metal_helperToStencilOperation(desc->stencil_back.pass_op);
			stencil_back.depthFailureOperation = metal_helperToStencilOperation(desc->stencil_back.depth_fail_op);
			stencil_back.stencilFailureOperation = metal_helperToStencilOperation(desc->stencil_back.fail_op);
			stencil_back.stencilCompareFunction = metal_helperToCompareFunction(desc->stencil_back.compare_op);
			stencil_back.readMask = desc->stencil_read_mask;
			stencil_back.writeMask = desc->stencil_write_mask;

			depth_stencil_info.backFaceStencil = stencil_back;
		}

		metal_depth_stencil_state = [device_ptr->device newDepthStencilStateWithDescriptor: depth_stencil_info];

		if (!metal_depth_stencil_state)
			return OPAL_METAL_ERROR;

		assert(error == nil);

		[metal_depth_stencil_state retain];
		[metal_render_pipeline retain];
	}

	// create opal struct
	Metal_GraphicsPipeline result = {0};
	result.pipeline = metal_render_pipeline;
	result.primitive_type = metal_helperToPrimitiveType(desc->primitive_type);
	result.cull_mode = metal_helperToCullMode(desc->cull_mode);
	result.winding = metal_helperToWinding(desc->front_face);
	result.depth_stencil_state = metal_depth_stencil_state;

	*pipeline = (Opal_GraphicsPipeline)opal_poolAddElement(&device_ptr->graphics_pipelines, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateMeshletPipeline(Opal_Device this, const Opal_MeshletPipelineDesc *desc, Opal_GraphicsPipeline *pipeline)
{
	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	OPAL_UNUSED(desc);
	OPAL_UNUSED(pipeline);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCreateComputePipeline(Opal_Device this, const Opal_ComputePipelineDesc *desc, Opal_ComputePipeline *pipeline)
{
	assert(this);
	assert(desc);
	assert(pipeline);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_PipelineLayout *pipeline_layout_ptr = (Metal_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)desc->pipeline_layout);
	assert(pipeline_layout_ptr);

	id<MTLComputePipelineState> metal_compute_pipeline = nil;

	@autoreleasepool
	{
		Metal_Shader *shader_ptr = (Metal_Shader *)opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->compute_function.shader);
		if (shader_ptr == NULL)
			return OPAL_METAL_ERROR;

		NSString *shader_function_name = [NSString stringWithUTF8String: desc->compute_function.name];
		id<MTLFunction> shader_function = [shader_ptr->library newFunctionWithName: shader_function_name];

		NSError *error = nil;
		metal_compute_pipeline = [device_ptr->device newComputePipelineStateWithFunction: shader_function error: &error];

		[shader_function release];

		if (!metal_compute_pipeline)
			return OPAL_METAL_ERROR;

		assert(error == nil);

		[metal_compute_pipeline retain];
	}

	// create opal struct
	Metal_ComputePipeline result = {0};
	result.pipeline = metal_compute_pipeline;
	result.threadgroup_size.width = desc->threadgroup_size_x;
	result.threadgroup_size.height = desc->threadgroup_size_y;
	result.threadgroup_size.depth = desc->threadgroup_size_z;

	*pipeline = (Opal_ComputePipeline)opal_poolAddElement(&device_ptr->compute_pipelines, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCreateRaytracePipeline(Opal_Device this, const Opal_RaytracePipelineDesc *desc, Opal_RaytracePipeline *pipeline)
{
	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	OPAL_UNUSED(desc);
	OPAL_UNUSED(pipeline);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCreateSwapchain(Opal_Device this, const Opal_SwapchainDesc *desc, Opal_Swapchain *swapchain)
{
	assert(this);
	assert(desc);
	assert(desc->surface);
	assert(swapchain);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_Instance *instance_ptr = device_ptr->instance;

	CGColorSpaceRef metal_colorspace = nil;

	// surface
	Metal_Surface *surface_ptr = (Metal_Surface *)opal_poolGetElement(&instance_ptr->surfaces, (Opal_PoolHandle)desc->surface);
	assert(surface_ptr);

	CAMetalLayer *layer_ptr = surface_ptr->layer;
	assert(layer_ptr);

	if (desc->old_swapchain != OPAL_NULL_HANDLE)
		metal_deviceDestroySwapchain(this, desc->old_swapchain);

	@autoreleasepool
	{
		// surface capabilities
		if (desc->mode == OPAL_PRESENT_MODE_MAILBOX)
			return OPAL_SWAPCHAIN_PRESENT_MODE_NOT_SUPPORTED;

		uint32_t num_textures = (desc->mode == OPAL_PRESENT_MODE_IMMEDIATE) ? 2 : 3;

		// surface format
		MTLPixelFormat format = metal_helperToPixelFormat(desc->format.texture_format);
		if (format == MTLPixelFormatInvalid)
			return OPAL_SWAPCHAIN_FORMAT_NOT_SUPPORTED;

		CFStringRef colorspace_name = metal_helperToColorspaceName(desc->format.color_space);
		if (!colorspace_name)
			return OPAL_SWAPCHAIN_COLOR_SPACE_NOT_SUPPORTED;

		// config
		metal_colorspace = CGColorSpaceCreateWithName(colorspace_name);

		layer_ptr.device = device_ptr->device;
		layer_ptr.drawableSize = layer_ptr.frame.size;
		layer_ptr.pixelFormat = format;
		layer_ptr.colorspace = metal_colorspace;
		layer_ptr.framebufferOnly = (desc->usage == OPAL_TEXTURE_USAGE_FRAMEBUFFER_ATTACHMENT);
		layer_ptr.displaySyncEnabled = (desc->mode != OPAL_PRESENT_MODE_IMMEDIATE);
		layer_ptr.maximumDrawableCount = num_textures;
	}

	// create opal struct
	Metal_Swapchain result = {0};
	result.surface = desc->surface;
	result.queue = desc->queue;
	result.colorspace = metal_colorspace;
	result.format = desc->format.texture_format;

	*swapchain = (Opal_Swapchain)opal_poolAddElement(&device_ptr->swapchains, &result);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroySemaphore(Opal_Device this, Opal_Semaphore semaphore)
{
	assert(this);
	assert(semaphore);

	Opal_PoolHandle handle = (Opal_PoolHandle)semaphore;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_Device *device_ptr = (Metal_Device *)this;
	Metal_Semaphore *semaphore_ptr = (Metal_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, handle);
	assert(semaphore_ptr);

	opal_poolRemoveElement(&device_ptr->semaphores, handle);

	metal_destroySemaphore(device_ptr, semaphore_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyFence(Opal_Device this, Opal_Fence fence)
{
	assert(this);
	assert(fence);

	Opal_PoolHandle handle = (Opal_PoolHandle)fence;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_Device *device_ptr = (Metal_Device *)this;
	Metal_Fence *fence_ptr = (Metal_Fence *)opal_poolGetElement(&device_ptr->fences, handle);
	assert(fence_ptr);

	opal_poolRemoveElement(&device_ptr->fences, handle);

	metal_destroyFence(device_ptr, fence_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyBuffer(Opal_Device this, Opal_Buffer buffer)
{
	assert(this);
	assert(buffer);

	Opal_PoolHandle handle = (Opal_PoolHandle)buffer;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_Device *device_ptr = (Metal_Device *)this;
	Metal_Buffer *buffer_ptr = (Metal_Buffer *)opal_poolGetElement(&device_ptr->buffers, handle);
	assert(buffer_ptr);

	opal_poolRemoveElement(&device_ptr->buffers, handle);

	metal_destroyBuffer(device_ptr, buffer_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyTexture(Opal_Device this, Opal_Texture texture)
{
	assert(this);
	assert(texture);

	Opal_PoolHandle handle = (Opal_PoolHandle)texture;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_Device *device_ptr = (Metal_Device *)this;
	Metal_Texture *texture_ptr = (Metal_Texture *)opal_poolGetElement(&device_ptr->textures, handle);
	assert(texture_ptr);
	assert(texture_ptr->swapchain_texture == 0);

	opal_poolRemoveElement(&device_ptr->textures, handle);

	metal_destroyTexture(device_ptr, texture_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyTextureView(Opal_Device this, Opal_TextureView texture_view)
{
	assert(this);
	assert(texture_view);

	Opal_PoolHandle handle = (Opal_PoolHandle)texture_view;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_Device *device_ptr = (Metal_Device *)this;
	Metal_TextureView *texture_view_ptr = (Metal_TextureView *)opal_poolGetElement(&device_ptr->texture_views, handle);
	assert(texture_view_ptr);
	assert(texture_view_ptr->swapchain_texture == 0);

	opal_poolRemoveElement(&device_ptr->texture_views, handle);

	metal_destroyTextureView(device_ptr, texture_view_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroySampler(Opal_Device this, Opal_Sampler sampler)
{
	assert(this);
	assert(sampler);

	Opal_PoolHandle handle = (Opal_PoolHandle)sampler;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_Device *device_ptr = (Metal_Device *)this;
	Metal_Sampler *sampler_ptr = (Metal_Sampler *)opal_poolGetElement(&device_ptr->samplers, handle);
	assert(sampler_ptr);

	opal_poolRemoveElement(&device_ptr->samplers, handle);

	metal_destroySampler(device_ptr, sampler_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyAccelerationStructure(Opal_Device this, Opal_AccelerationStructure acceleration_structure)
{
	assert(this);
	assert(acceleration_structure);

	Opal_PoolHandle handle = (Opal_PoolHandle)acceleration_structure;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_Device *device_ptr = (Metal_Device *)this;
	Metal_AccelerationStructure *acceleration_structure_ptr = (Metal_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, handle);
	assert(acceleration_structure_ptr);

	opal_poolRemoveElement(&device_ptr->acceleration_structures, handle);

	metal_destroyAccelerationStructure(device_ptr, acceleration_structure_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyShaderBindingTable(Opal_Device this, Opal_ShaderBindingTable shader_binding_table)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(shader_binding_table);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceDestroyCommandAllocator(Opal_Device this, Opal_CommandAllocator command_allocator)
{
	assert(this);
	assert(command_allocator);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Opal_PoolHandle handle = (Opal_PoolHandle)command_allocator;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_CommandAllocator *command_allocator_ptr = (Metal_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, handle);
	assert(command_allocator_ptr);

	metal_destroyCommandAllocator(device_ptr, command_allocator_ptr);

	opal_poolRemoveElement(&device_ptr->command_allocators, handle);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyCommandBuffer(Opal_Device this, Opal_CommandBuffer command_buffer)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);

	Metal_CommandAllocator *command_allocator_ptr = (Metal_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, (Opal_PoolHandle)command_buffer_ptr->command_allocator);
	assert(command_allocator_ptr);

	assert(command_allocator_ptr->command_buffer_usage > 0);
	command_allocator_ptr->command_buffer_usage--;

	metal_destroyCommandBuffer(device_ptr, command_buffer_ptr);

	opal_poolRemoveElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyShader(Opal_Device this, Opal_Shader shader)
{
	assert(this);
	assert(shader);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Opal_PoolHandle handle = (Opal_PoolHandle)shader;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_Shader *shader_ptr = (Metal_Shader *)opal_poolGetElement(&device_ptr->shaders, handle);
	assert(shader_ptr);

	metal_destroyShader(device_ptr, shader_ptr);

	opal_poolRemoveElement(&device_ptr->shaders, handle);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyDescriptorHeap(Opal_Device this, Opal_DescriptorHeap descriptor_heap)
{
	assert(this);
	assert(descriptor_heap);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Opal_PoolHandle handle = (Opal_PoolHandle)descriptor_heap;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_DescriptorHeap *descriptor_heap_ptr = (Metal_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, handle);
	assert(descriptor_heap_ptr);

	metal_destroyDescriptorHeap(device_ptr, descriptor_heap_ptr);

	opal_poolRemoveElement(&device_ptr->descriptor_heaps, handle);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyDescriptorSetLayout(Opal_Device this, Opal_DescriptorSetLayout descriptor_set_layout)
{
	assert(this);
	assert(descriptor_set_layout);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Opal_PoolHandle handle = (Opal_PoolHandle)descriptor_set_layout;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_DescriptorSetLayout *descriptor_set_layout_ptr = (Metal_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, handle);
	assert(descriptor_set_layout_ptr);

	metal_destroyDescriptorSetLayout(device_ptr, descriptor_set_layout_ptr);

	opal_poolRemoveElement(&device_ptr->descriptor_set_layouts, handle);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyPipelineLayout(Opal_Device this, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(pipeline_layout);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline_layout;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_PipelineLayout *pipeline_layout_ptr = (Metal_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, handle);
	assert(pipeline_layout_ptr);

	metal_destroyPipelineLayout(device_ptr, pipeline_layout_ptr);

	opal_poolRemoveElement(&device_ptr->pipeline_layouts, handle);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyGraphicsPipeline(Opal_Device this, Opal_GraphicsPipeline pipeline)
{
	assert(this);
	assert(pipeline);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_GraphicsPipeline *pipeline_ptr = (Metal_GraphicsPipeline *)opal_poolGetElement(&device_ptr->graphics_pipelines, handle);
	assert(pipeline_ptr);

	metal_destroyGraphicsPipeline(device_ptr, pipeline_ptr);

	opal_poolRemoveElement(&device_ptr->graphics_pipelines, handle);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyComputePipeline(Opal_Device this, Opal_ComputePipeline pipeline)
{
	assert(this);
	assert(pipeline);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_ComputePipeline *pipeline_ptr = (Metal_ComputePipeline *)opal_poolGetElement(&device_ptr->compute_pipelines, handle);
	assert(pipeline_ptr);

	metal_destroyComputePipeline(device_ptr, pipeline_ptr);

	opal_poolRemoveElement(&device_ptr->compute_pipelines, handle);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroyRaytracePipeline(Opal_Device this, Opal_RaytracePipeline pipeline)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(pipeline);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceDestroySwapchain(Opal_Device this, Opal_Swapchain swapchain)
{
	assert(this);
	assert(swapchain);

	Opal_PoolHandle handle = (Opal_PoolHandle)swapchain;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Metal_Device *device_ptr = (Metal_Device *)this;
	Metal_Swapchain *swapchain_ptr = (Metal_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, handle);
	assert(swapchain_ptr);

	opal_poolRemoveElement(&device_ptr->swapchains, handle);

	metal_destroySwapchain(device_ptr, swapchain_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceDestroy(Opal_Device this)
{
	assert(this);

	Metal_Device *ptr = (Metal_Device *)this;

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->swapchains);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_Swapchain *swapchain_ptr = (Metal_Swapchain *)opal_poolGetElementByIndex(&ptr->swapchains, head);
			metal_destroySwapchain(ptr, swapchain_ptr);

			head = opal_poolGetNextIndex(&ptr->swapchains, head);
		}

		opal_poolShutdown(&ptr->swapchains);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->compute_pipelines);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_ComputePipeline *pipeline_ptr = (Metal_ComputePipeline *)opal_poolGetElementByIndex(&ptr->compute_pipelines, head);
			metal_destroyComputePipeline(ptr, pipeline_ptr);

			head = opal_poolGetNextIndex(&ptr->compute_pipelines, head);
		}

		opal_poolShutdown(&ptr->compute_pipelines);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->graphics_pipelines);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_GraphicsPipeline *pipeline_ptr = (Metal_GraphicsPipeline *)opal_poolGetElementByIndex(&ptr->graphics_pipelines, head);
			metal_destroyGraphicsPipeline(ptr, pipeline_ptr);

			head = opal_poolGetNextIndex(&ptr->graphics_pipelines, head);
		}

		opal_poolShutdown(&ptr->graphics_pipelines);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->pipeline_layouts);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_PipelineLayout *pipeline_layout_ptr = (Metal_PipelineLayout *)opal_poolGetElementByIndex(&ptr->pipeline_layouts, head);
			metal_destroyPipelineLayout(ptr, pipeline_layout_ptr);

			head = opal_poolGetNextIndex(&ptr->pipeline_layouts, head);
		}

		opal_poolShutdown(&ptr->pipeline_layouts);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->descriptor_sets);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_DescriptorSet *descriptor_set_ptr = (Metal_DescriptorSet *)opal_poolGetElementByIndex(&ptr->descriptor_sets, head);
			metal_destroyDescriptorSet(ptr, descriptor_set_ptr);

			head = opal_poolGetNextIndex(&ptr->descriptor_sets, head);
		}

		opal_poolShutdown(&ptr->descriptor_sets);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->descriptor_set_layouts);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_DescriptorSetLayout *descriptor_set_layout_ptr = (Metal_DescriptorSetLayout *)opal_poolGetElementByIndex(&ptr->descriptor_set_layouts, head);
			metal_destroyDescriptorSetLayout(ptr, descriptor_set_layout_ptr);

			head = opal_poolGetNextIndex(&ptr->descriptor_set_layouts, head);
		}

		opal_poolShutdown(&ptr->descriptor_set_layouts);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->descriptor_heaps);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_DescriptorHeap *descriptor_heap_ptr = (Metal_DescriptorHeap *)opal_poolGetElementByIndex(&ptr->descriptor_heaps, head);
			metal_destroyDescriptorHeap(ptr, descriptor_heap_ptr);

			head = opal_poolGetNextIndex(&ptr->descriptor_heaps, head);
		}

		opal_poolShutdown(&ptr->descriptor_heaps);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->shaders);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_Shader *shader_ptr = (Metal_Shader *)opal_poolGetElementByIndex(&ptr->shaders, head);
			metal_destroyShader(ptr, shader_ptr);

			head = opal_poolGetNextIndex(&ptr->shaders, head);
		}

		opal_poolShutdown(&ptr->shaders);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->command_buffers);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElementByIndex(&ptr->command_buffers, head);
			metal_destroyCommandBuffer(ptr, command_buffer_ptr);

			head = opal_poolGetNextIndex(&ptr->command_buffers, head);
		}

		opal_poolShutdown(&ptr->command_buffers);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->command_allocators);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_CommandAllocator *command_allocator_ptr = (Metal_CommandAllocator *)opal_poolGetElementByIndex(&ptr->command_allocators, head);
			metal_destroyCommandAllocator(ptr, command_allocator_ptr);

			head = opal_poolGetNextIndex(&ptr->command_allocators, head);
		}

		opal_poolShutdown(&ptr->command_allocators);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->acceleration_structures);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_AccelerationStructure *acceleration_structure_ptr = (Metal_AccelerationStructure *)opal_poolGetElementByIndex(&ptr->acceleration_structures, head);
			metal_destroyAccelerationStructure(ptr, acceleration_structure_ptr);

			head = opal_poolGetNextIndex(&ptr->acceleration_structures, head);
		}

		opal_poolShutdown(&ptr->acceleration_structures);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->samplers);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_Sampler *sampler_ptr = (Metal_Sampler *)opal_poolGetElementByIndex(&ptr->samplers, head);
			metal_destroySampler(ptr, sampler_ptr);

			head = opal_poolGetNextIndex(&ptr->samplers, head);
		}

		opal_poolShutdown(&ptr->samplers);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->texture_views);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_TextureView *texture_view_ptr = (Metal_TextureView *)opal_poolGetElementByIndex(&ptr->texture_views, head);
			metal_destroyTextureView(ptr, texture_view_ptr);

			head = opal_poolGetNextIndex(&ptr->texture_views, head);
		}

		opal_poolShutdown(&ptr->texture_views);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->textures);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_Texture *texture_ptr = (Metal_Texture *)opal_poolGetElementByIndex(&ptr->textures, head);
			metal_destroyTexture(ptr, texture_ptr);

			head = opal_poolGetNextIndex(&ptr->textures, head);
		}

		opal_poolShutdown(&ptr->textures);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->buffers);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_Buffer *buffer_ptr = (Metal_Buffer *)opal_poolGetElementByIndex(&ptr->buffers, head);
			metal_destroyBuffer(ptr, buffer_ptr);

			head = opal_poolGetNextIndex(&ptr->buffers, head);
		}

		opal_poolShutdown(&ptr->buffers);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->fences);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_Fence *fence_ptr = (Metal_Fence *)opal_poolGetElementByIndex(&ptr->fences, head);
			metal_destroyFence(ptr, fence_ptr);

			head = opal_poolGetNextIndex(&ptr->fences, head);
		}

		opal_poolShutdown(&ptr->fences);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->semaphores);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_Semaphore *semaphore_ptr = (Metal_Semaphore *)opal_poolGetElementByIndex(&ptr->semaphores, head);
			metal_destroySemaphore(ptr, semaphore_ptr);

			head = opal_poolGetNextIndex(&ptr->semaphores, head);
		}

		opal_poolShutdown(&ptr->semaphores);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->queues);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Metal_Queue *queue_ptr = (Metal_Queue *)opal_poolGetElementByIndex(&ptr->queues, head);
			metal_destroyQueue(ptr, queue_ptr);

			head = opal_poolGetNextIndex(&ptr->queues, head);
		}

		opal_poolShutdown(&ptr->queues);
	}

	for (uint32_t i = 0; i < OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX; ++i)
		free(ptr->queue_handles[i]);

	opal_bumpShutdown(&ptr->bump);

	@autoreleasepool
	{
		Opal_Result result = metal_allocatorShutdown(ptr);
		assert(result == OPAL_SUCCESS);

		OPAL_UNUSED(result);

		[ptr->device release];
		[ptr->device_lost_handler release];
		[ptr->loss_token release];
	}

	free(ptr);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceBuildShaderBindingTable(Opal_Device this, Opal_ShaderBindingTable shader_binding_table, const Opal_ShaderBindingTableBuildDesc *desc)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(shader_binding_table);
	OPAL_UNUSED(desc);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceBuildAccelerationStructureInstanceBuffer(Opal_Device this, const Opal_AccelerationStructureInstanceBufferBuildDesc *desc)
{
	assert(this);
	assert(desc);

	Metal_Device *device_ptr = (Metal_Device *)this;

	uint8_t *dst_data;
	Opal_Result result = metal_deviceMapBuffer(this, desc->buffer.buffer, (void **)&dst_data);
	if (result != OPAL_SUCCESS)
		return result;

	dst_data += desc->buffer.offset;

	for (uint32_t i = 0; i < desc->num_instances; ++i)
	{
		const Opal_AccelerationStructureInstance *opal_instance = &desc->instances[i];
		MTLIndirectAccelerationStructureInstanceDescriptor *metal_instance = (MTLIndirectAccelerationStructureInstanceDescriptor *)dst_data;

		Metal_AccelerationStructure *blas_ptr = (Metal_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)opal_instance->blas);
		assert(blas_ptr);

		for (uint32_t col = 0; col < 4; ++col)
		{
			metal_instance->transformationMatrix.columns[col].x = opal_instance->transform[0][col];
			metal_instance->transformationMatrix.columns[col].y = opal_instance->transform[1][col];
			metal_instance->transformationMatrix.columns[col].z = opal_instance->transform[2][col];
		}

		metal_instance->userID = opal_instance->custom_index;
		metal_instance->mask = opal_instance->mask;
		metal_instance->intersectionFunctionTableOffset = opal_instance->intersection_index_offset;
		metal_instance->options = metal_helperToAccelerationStructureInstanceOptions(opal_instance->flags);
		metal_instance->accelerationStructureID = blas_ptr->acceleration_structure.gpuResourceID;

		dst_data += sizeof(MTLIndirectAccelerationStructureInstanceDescriptor);
	}

	return metal_deviceUnmapBuffer(this, desc->buffer.buffer);
}

static Opal_Result metal_deviceResetCommandAllocator(Opal_Device this, Opal_CommandAllocator command_allocator)
{
	assert(this);
	assert(command_allocator);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandAllocator *command_allocator_ptr = (Metal_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, (Opal_PoolHandle)command_allocator);
	assert(command_allocator_ptr);

	// TODO: fix memory leak caused by orphaned Metal_CommandBuffer instances

	OPAL_UNUSED(command_allocator_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceAllocateDescriptorSet(Opal_Device this, const Opal_DescriptorSetAllocationDesc *desc, Opal_DescriptorSet *descriptor_set)
{
	assert(this);
	assert(desc);
	assert(descriptor_set);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	id<MTLDevice> metal_device = device_ptr->device;

	Metal_DescriptorSetLayout *descriptor_set_layout_ptr = (Metal_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)desc->layout);
	assert(descriptor_set_layout_ptr);

	Metal_DescriptorSet result = {0};
	result.allocation.metadata = OPAL_NODE_INDEX_NULL;

	uint32_t dynamic = (descriptor_set_layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0;

	if (dynamic)
	{
		assert(desc->num_entries <= descriptor_set_layout_ptr->num_descriptors);

		result.dynamic_entries = (Opal_DescriptorSetEntry *)malloc(sizeof(Opal_DescriptorSetEntry) * descriptor_set_layout_ptr->num_descriptors);
		memset(result.dynamic_entries, 0, sizeof(Opal_DescriptorSetEntry) * descriptor_set_layout_ptr->num_descriptors);
	}
	else
	{
		Metal_DescriptorHeap *descriptor_heap_ptr = (Metal_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)desc->heap);
		assert(descriptor_heap_ptr);

		Opal_Result opal_result = opal_heapAlloc(&descriptor_heap_ptr->heap, descriptor_set_layout_ptr->num_blocks, &result.allocation);
		if (opal_result != OPAL_SUCCESS)
			return opal_result;

		uint32_t block_alignment = 256;
		result.buffer_offset = result.allocation.offset * block_alignment;
	}

	result.layout = desc->layout;
	result.heap = desc->heap;

	*descriptor_set = (Opal_DescriptorSet)opal_poolAddElement(&device_ptr->descriptor_sets, &result);

	if (desc->num_entries == 0)
		return OPAL_SUCCESS;

	assert(desc->entries);

	Opal_Result opal_result = metal_deviceUpdateDescriptorSet(this, *descriptor_set, desc->num_entries, desc->entries);
	if (opal_result != OPAL_SUCCESS)
	{
		metal_deviceFreeDescriptorSet(this, *descriptor_set);
		*descriptor_set = OPAL_NULL_HANDLE;
	}

	return opal_result;
}

static Opal_Result metal_deviceFreeDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(descriptor_set);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_DescriptorSet *descriptor_set_ptr = (Metal_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	metal_destroyDescriptorSet(device_ptr, descriptor_set_ptr);

	opal_poolRemoveElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceMapBuffer(Opal_Device this, Opal_Buffer buffer, void **ptr)
{
	assert(this);
	assert(buffer);
	assert(ptr);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_Buffer *buffer_ptr = (Metal_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer);
	assert(buffer_ptr);

	void *buffer_data = buffer_ptr->buffer.contents;
	if (buffer_data == NULL)
		return OPAL_METAL_ERROR;

	*ptr = buffer_data;
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceUnmapBuffer(Opal_Device this, Opal_Buffer buffer)
{
	assert(this);
	assert(buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;
	Metal_Buffer *buffer_ptr = (Metal_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer);
	assert(buffer_ptr);

	OPAL_UNUSED(buffer_ptr);

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceWriteBuffer(Opal_Device this, Opal_Buffer buffer, uint64_t offset, const void *data, uint64_t size)
{
	assert(this);
	assert(buffer);
	assert(data);
	assert(size > 0);

	uint8_t *ptr = NULL;
	Opal_Result result = metal_deviceMapBuffer(this, buffer, (void **)&ptr);
	if (result != OPAL_SUCCESS)
		return result;

	memcpy(ptr + offset, data, size);

	return metal_deviceUnmapBuffer(this, buffer);
}

static Opal_Result metal_deviceUpdateDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set, uint32_t num_entries, const Opal_DescriptorSetEntry *entries)
{
	assert(this);
	assert(descriptor_set);

	Metal_Device *device_ptr = (Metal_Device *)this;
	id<MTLDevice> metal_device = device_ptr->device;

	Metal_DescriptorSet *descriptor_set_ptr = (Metal_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	Metal_DescriptorSetLayout *descriptor_set_layout_ptr = (Metal_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)descriptor_set_ptr->layout);
	assert(descriptor_set_layout_ptr);

	typedef struct DescriptorIndices_t
	{
		uint32_t layout;
		uint32_t entry;
	} DescriptorIndices;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(DescriptorIndices) * num_entries);

	uint32_t num_indices = 0;
	DescriptorIndices *layout_indices = (DescriptorIndices *)device_ptr->bump.data;

	// TODO: replace naive O(N) layout <-> binding search loop by O(1) hashmap lookup
	for (uint32_t i = 0; i < num_entries; ++i)
	{
		const Opal_DescriptorSetEntry *entry = &entries[i];

		uint32_t index = UINT32_MAX;
		for (uint32_t j = 0; j < descriptor_set_layout_ptr->num_descriptors; ++j)
		{
			const Metal_DescriptorInfo *info = &descriptor_set_layout_ptr->descriptors[j];
			if (info->binding == entry->binding)
			{
				index = j;
				break;
			}
		}

		assert(index != UINT32_MAX);

		layout_indices[num_indices].entry = i;
		layout_indices[num_indices].layout = index;
		num_indices++;
	}

	uint32_t dynamic = (descriptor_set_layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0;

	if (dynamic)
	{
		for (uint32_t i = 0; i < num_indices; ++i)
		{
			uint32_t layout_index = layout_indices[i].layout;
			uint32_t entry_index = layout_indices[i].entry;

			Opal_DescriptorSetEntry *dst_entry = &descriptor_set_ptr->dynamic_entries[layout_index];
			const Opal_DescriptorSetEntry *src_entry = &entries[entry_index];

			memcpy(dst_entry, src_entry, sizeof(Opal_DescriptorSetEntry));
		}

		return OPAL_SUCCESS;
	}

	Metal_DescriptorHeap *descriptor_heap_ptr = (Metal_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)descriptor_set_ptr->heap);
	assert(descriptor_heap_ptr);

	@autoreleasepool
	{
		id<MTLArgumentEncoder> metal_encoder = descriptor_set_layout_ptr->encoder;

		if (num_indices > 0)
		{
			if (metal_encoder == nil)
				return OPAL_METAL_ERROR;

			[metal_encoder setArgumentBuffer: descriptor_heap_ptr->buffer offset: descriptor_set_ptr->buffer_offset];
		}

		for (uint32_t i = 0; i < num_indices; ++i)
		{
			uint32_t layout_index = layout_indices[i].layout;
			uint32_t entry_index = layout_indices[i].entry;

			const Metal_DescriptorInfo *info = &descriptor_set_layout_ptr->descriptors[layout_index];
			assert(info->api_type != MTLDataTypeNone);

			const Opal_DescriptorSetEntry *entry = &entries[entry_index];
			assert(info->binding == entry->binding);

			uint32_t binding = entry->binding;
		
			switch (info->api_type)
			{
				case MTLDataTypePointer:
				{
					Opal_Buffer buffer = OPAL_NULL_HANDLE;
					uint64_t offset = 0;

					if (info->opal_type == OPAL_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
					{
						buffer = entry->data.buffer_view.buffer;
						offset = entry->data.buffer_view.offset;
					}
					else
					{
						buffer = entry->data.storage_buffer_view.buffer;
						offset = entry->data.storage_buffer_view.offset;
					}

					Metal_Buffer *buffer_ptr = (Metal_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer);
					assert(buffer_ptr);

					[metal_encoder setBuffer: buffer_ptr->buffer offset: offset atIndex: binding];
				}
				break;

				case MTLDataTypeTexture:
				{
					Opal_TextureView data = entry->data.texture_view;

					Metal_TextureView *texture_view_ptr = (Metal_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)data);
					assert(texture_view_ptr);
					assert(texture_view_ptr->plane_count == 1);

					[metal_encoder setTexture: texture_view_ptr->texture_view atIndex: binding];
				}
				break;

				case MTLDataTypeSampler:
				{
					Opal_Sampler data = entry->data.sampler;

					Metal_Sampler *sampler_ptr = (Metal_Sampler *)opal_poolGetElement(&device_ptr->samplers, (Opal_PoolHandle)data);
					assert(sampler_ptr);

					[metal_encoder setSamplerState: sampler_ptr->sampler atIndex: binding];
				}
				break;

				case MTLDataTypeInstanceAccelerationStructure:
				{
					Opal_AccelerationStructure data = entry->data.acceleration_structure;

					Metal_AccelerationStructure *acceleration_structure_ptr = (Metal_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)data);
					assert(acceleration_structure_ptr);

					[metal_encoder setAccelerationStructure: acceleration_structure_ptr->acceleration_structure atIndex: binding];
				}
				break;

				default: assert(0); return OPAL_METAL_ERROR;
			}
		}
	}

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceBeginCommandBuffer(Opal_Device this, Opal_CommandBuffer command_buffer)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pool == nil);
	assert(command_buffer_ptr->command_buffer == nil);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);

	Metal_Queue *queue_ptr = (Metal_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)command_buffer_ptr->queue);
	assert(queue_ptr);

	id<MTLCommandBuffer> metal_command_buffer = nil;

	@autoreleasepool
	{
		metal_command_buffer = [queue_ptr->queue commandBufferWithUnretainedReferences];
		if (!metal_command_buffer)
			return OPAL_METAL_ERROR;

		[metal_command_buffer retain];
	}

	command_buffer_ptr->command_buffer = metal_command_buffer;
	command_buffer_ptr->pool = [[NSAutoreleasePool alloc] init];
	command_buffer_ptr->pipeline_layout = OPAL_NULL_HANDLE;

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceEndCommandBuffer(Opal_Device this, Opal_CommandBuffer command_buffer)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->pool);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);

	[command_buffer_ptr->pool drain];
	command_buffer_ptr->pool = nil;
	command_buffer_ptr->pipeline_layout = OPAL_NULL_HANDLE;

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceQuerySemaphore(Opal_Device this, Opal_Semaphore semaphore, uint64_t *value)
{
	assert(this);
	assert(semaphore);
	assert(value);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_Semaphore *semaphore_ptr = (Metal_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)semaphore);
	assert(semaphore_ptr);

	if (!semaphore_ptr->shared_event)
		return OPAL_METAL_ERROR;

	*value = semaphore_ptr->shared_event.signaledValue;
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceSignalSemaphore(Opal_Device this, Opal_Semaphore semaphore, uint64_t value)
{
	assert(this);
	assert(semaphore);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_Semaphore *semaphore_ptr = (Metal_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)semaphore);
	assert(semaphore_ptr);

	if (!semaphore_ptr->shared_event)
		return OPAL_METAL_ERROR;

	semaphore_ptr->shared_event.signaledValue = value;
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceWaitSemaphore(Opal_Device this, Opal_Semaphore semaphore, uint64_t value, uint64_t timeout_milliseconds)
{
	assert(this);
	assert(semaphore);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_Semaphore *semaphore_ptr = (Metal_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)semaphore);
	assert(semaphore_ptr);

	if (!semaphore_ptr->shared_event)
		return OPAL_METAL_ERROR;

	BOOL signaled;
	@autoreleasepool
	{
		signaled = [semaphore_ptr->shared_event waitUntilSignaledValue: value timeoutMS: timeout_milliseconds];
	}

	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	if (!signaled)
		return OPAL_WAIT_TIMEOUT;

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceWaitQueue(Opal_Device this, Opal_Queue queue)
{
	assert(this);
	assert(queue);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_Queue *queue_ptr = (Metal_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)queue);
	assert(queue_ptr);

	@autoreleasepool
	{
		id<MTLCommandBuffer> wait_command_buffer = [queue_ptr->queue commandBufferWithUnretainedReferences];
		assert(wait_command_buffer);

		[wait_command_buffer addCompletedHandler: device_ptr->device_lost_handler];
		[wait_command_buffer commit];
		[wait_command_buffer waitUntilCompleted];

		if (device_ptr->loss_token.cancelled)
			return OPAL_DEVICE_LOST;

		if (wait_command_buffer.status != MTLCommandBufferStatusCompleted)
			return OPAL_METAL_ERROR;
	}

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceWaitIdle(Opal_Device this)
{
	assert(this);
	Metal_Device *device_ptr = (Metal_Device *)this;

	for (uint32_t i = 0; i < OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX; ++i)
	{
		uint32_t queue_count = device_ptr->device_engines_info.queue_counts[i];
		const Opal_Queue *queues = device_ptr->queue_handles[i];

		for (uint32_t j = 0; j < queue_count; ++j)
		{
			Opal_Result result = metal_deviceWaitQueue(this, queues[j]);
			if (result != OPAL_SUCCESS)
				return result;
		}
	}

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceSubmit(Opal_Device this, Opal_Queue queue, const Opal_SubmitDesc *desc)
{
	assert(this);
	assert(queue);
	assert(desc);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_Queue *queue_ptr = (Metal_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)queue);
	assert(queue_ptr);

	@autoreleasepool
	{
		if (desc->num_wait_semaphores > 0 || desc->num_wait_swapchains > 0)
		{
			id<MTLCommandBuffer> wait_command_buffer = [queue_ptr->queue commandBufferWithUnretainedReferences];
			assert(wait_command_buffer);

			for (uint32_t i = 0; i < desc->num_wait_semaphores; ++i)
			{
				Metal_Semaphore *semaphore_ptr = (Metal_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)desc->wait_semaphores[i]);
				assert(semaphore_ptr);

				uint64_t value = desc->wait_values[i];

				[wait_command_buffer encodeWaitForEvent: semaphore_ptr->event value: value];
			}

			for (uint32_t i = 0; i < desc->num_wait_swapchains; ++i)
			{
				Metal_Swapchain *swapchain_ptr = (Metal_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)desc->wait_swapchains[i]);
				assert(swapchain_ptr);

				// TODO: encode wait command
			}

			[wait_command_buffer addCompletedHandler: device_ptr->device_lost_handler];
			[wait_command_buffer commit];
		}

		for (uint32_t i = 0; i < desc->num_command_buffers; ++i)
		{
			Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)desc->command_buffers[i]);
			assert(command_buffer_ptr);
			assert(command_buffer_ptr->command_buffer);
			assert(command_buffer_ptr->queue == queue);

			[command_buffer_ptr->command_buffer addCompletedHandler: device_ptr->device_lost_handler];
			[command_buffer_ptr->command_buffer commit];
			[command_buffer_ptr->command_buffer release];
			command_buffer_ptr->command_buffer = nil;
		}

		if (desc->num_signal_semaphores > 0 || desc->num_signal_swapchains > 0)
		{
			id<MTLCommandBuffer> signal_command_buffer = [queue_ptr->queue commandBufferWithUnretainedReferences];
			assert(signal_command_buffer);

			for (uint32_t i = 0; i < desc->num_signal_semaphores; ++i)
			{
				Metal_Semaphore *semaphore_ptr = (Metal_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)desc->signal_semaphores[i]);
				assert(semaphore_ptr);

				uint64_t value = desc->signal_values[i];

				[signal_command_buffer encodeSignalEvent: semaphore_ptr->event value: value];
			}

			for (uint32_t i = 0; i < desc->num_signal_swapchains; ++i)
			{
				Metal_Swapchain *swapchain_ptr = (Metal_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)desc->signal_swapchains[i]);
				assert(swapchain_ptr);

				// TODO: encode signal command
			}

			[signal_command_buffer addCompletedHandler: device_ptr->device_lost_handler];
			[signal_command_buffer commit];
		}
	}

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceAcquire(Opal_Device this, Opal_Swapchain swapchain, Opal_Texture *texture, Opal_TextureView *texture_view)
{
	assert(this);
	assert(swapchain);
	assert(texture);
	assert(texture_view);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_Instance *instance_ptr = device_ptr->instance;

	Metal_Swapchain *swapchain_ptr = (Metal_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)swapchain);
	assert(swapchain_ptr);

	Metal_Surface *surface_ptr = (Metal_Surface *)opal_poolGetElement(&instance_ptr->surfaces, (Opal_PoolHandle)swapchain_ptr->surface);
	assert(surface_ptr);

	// TODO: sync?
	// TODO: multiple acquires?

	assert(swapchain_ptr->current_texture == OPAL_NULL_HANDLE);
	assert(swapchain_ptr->current_texture_view == OPAL_NULL_HANDLE);
	assert(swapchain_ptr->current_drawable == nil);

	@autoreleasepool
	{
		id<CAMetalDrawable> drawable = [surface_ptr->layer nextDrawable];
		if (device_ptr->loss_token.cancelled)
			return OPAL_DEVICE_LOST;

		if (!drawable)
			return OPAL_WAIT_TIMEOUT;

		Metal_Texture texture_result = {0};
		texture_result.texture = drawable.texture;
		texture_result.format = drawable.texture.pixelFormat;
		texture_result.opal_format = swapchain_ptr->format;
		texture_result.samples = OPAL_SAMPLES_1;
		texture_result.layer_count = 1;
		texture_result.swapchain_texture = 1;

		Metal_TextureView result = {0};
		result.texture_view = drawable.texture;
		result.layer_count = 1;
		result.plane_count = 1;
		result.opal_format = swapchain_ptr->format;
		result.swapchain_texture = 1;

		Opal_PoolHandle texture_handle = opal_poolAddElement(&device_ptr->textures, &texture_result);
		assert(texture_handle != OPAL_POOL_HANDLE_NULL);

		Opal_PoolHandle handle = opal_poolAddElement(&device_ptr->texture_views, &result);
		assert(handle != OPAL_POOL_HANDLE_NULL);

		swapchain_ptr->current_texture = (Opal_Texture)texture_handle;
		swapchain_ptr->current_texture_view = (Opal_TextureView)handle;
		swapchain_ptr->current_drawable = [drawable retain];
	}

	*texture = swapchain_ptr->current_texture;
	*texture_view = swapchain_ptr->current_texture_view;
	return OPAL_SUCCESS;
}

static Opal_Result metal_devicePresent(Opal_Device this, Opal_Swapchain swapchain)
{
	assert(this);
	assert(swapchain);

	Metal_Device *device_ptr = (Metal_Device *)this;
	if (device_ptr->loss_token.cancelled)
		return OPAL_DEVICE_LOST;

	Metal_Swapchain *swapchain_ptr = (Metal_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)swapchain);
	assert(swapchain_ptr);

	Metal_Queue *queue_ptr = (Metal_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)swapchain_ptr->queue);
	assert(queue_ptr);

	@autoreleasepool
	{
		id<MTLCommandBuffer> present_command_buffer = [queue_ptr->queue commandBufferWithUnretainedReferences];
		if (!present_command_buffer)
			return OPAL_METAL_ERROR;

		[present_command_buffer presentDrawable: swapchain_ptr->current_drawable];
		[present_command_buffer addCompletedHandler: device_ptr->device_lost_handler];
		[present_command_buffer commit];

		[swapchain_ptr->current_drawable release];
	}

	Opal_Result opal_result = opal_poolRemoveElement(&device_ptr->textures, swapchain_ptr->current_texture);
	assert(opal_result == OPAL_SUCCESS);

	opal_result = opal_poolRemoveElement(&device_ptr->texture_views, swapchain_ptr->current_texture_view);
	assert(opal_result == OPAL_SUCCESS);

	swapchain_ptr->current_texture = OPAL_NULL_HANDLE;
	swapchain_ptr->current_texture_view = OPAL_NULL_HANDLE;
	swapchain_ptr->current_drawable = nil;

	// TODO: sync

	return opal_result;
}

static Opal_Result metal_deviceCmdSetDescriptorHeap(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorHeap descriptor_heap)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(descriptor_heap);

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdBeginGraphicsPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_FramebufferDesc *framebuffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);
	assert(framebuffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	MTLRenderPassDescriptor *info = [MTLRenderPassDescriptor new];
	if (!info)
		return OPAL_METAL_ERROR;

	for (uint32_t i = 0; i < framebuffer->num_color_attachments; ++i)
	{
		const Opal_FramebufferAttachment *opal_attachment = &framebuffer->color_attachments[i];

		Metal_TextureView *texture_view_ptr = (Metal_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)opal_attachment->texture_view);
		assert(texture_view_ptr);
		assert(texture_view_ptr->layer_count == 1);

		Metal_TextureView *resolve_texture_view_ptr = (Metal_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)opal_attachment->resolve_texture_view);
		assert(resolve_texture_view_ptr == NULL || resolve_texture_view_ptr->layer_count == 1);

		MTLLoadAction load_action = metal_helperToLoadAction(opal_attachment->load_op);
		MTLStoreAction store_action = metal_helperToStoreAction(opal_attachment->store_op, resolve_texture_view_ptr != NULL);

		info.colorAttachments[i].texture = texture_view_ptr->texture_view;
		info.colorAttachments[i].level = 0;
		info.colorAttachments[i].slice = 0;
		info.colorAttachments[i].loadAction = load_action;
		info.colorAttachments[i].storeAction = store_action;

		if (resolve_texture_view_ptr)
		{
			info.colorAttachments[i].resolveTexture = resolve_texture_view_ptr->texture_view;
			info.colorAttachments[i].resolveLevel = 0;
			info.colorAttachments[i].resolveSlice = 0;
		}

		Opal_ClearColor clear_color = opal_attachment->clear_value.color;
		info.colorAttachments[i].clearColor = MTLClearColorMake(clear_color.f[0], clear_color.f[1], clear_color.f[2], clear_color.f[3]);
	}

	if (framebuffer->depth_stencil_attachment)
	{
		const Opal_FramebufferAttachment *opal_attachment = framebuffer->depth_stencil_attachment;
		assert(opal_attachment->resolve_texture_view == OPAL_NULL_HANDLE);

		Metal_TextureView *texture_view_ptr = (Metal_TextureView *)opal_poolGetElement(&device_ptr->texture_views, (Opal_PoolHandle)opal_attachment->texture_view);
		assert(texture_view_ptr);
		assert(texture_view_ptr->plane_count == opal_formatGetPlaneCount(texture_view_ptr->opal_format));
		assert(texture_view_ptr->layer_count == 1);

		MTLLoadAction load_action = metal_helperToLoadAction(opal_attachment->load_op);
		MTLStoreAction store_action = metal_helperToStoreAction(opal_attachment->store_op, 0);

		info.depthAttachment.texture = texture_view_ptr->texture_view;
		info.depthAttachment.level = 0;
		info.depthAttachment.slice = 0;
		info.depthAttachment.clearDepth = opal_attachment->clear_value.depth_stencil.depth;
		info.depthAttachment.loadAction = load_action;
		info.depthAttachment.storeAction = store_action;

		if (opal_formatGetPlaneCount(texture_view_ptr->opal_format) == 2)
		{
			info.stencilAttachment.texture = texture_view_ptr->texture_view;
			info.stencilAttachment.level = 0;
			info.stencilAttachment.slice = 0;
			info.stencilAttachment.clearStencil = opal_attachment->clear_value.depth_stencil.stencil;
			info.stencilAttachment.loadAction = load_action;
			info.stencilAttachment.storeAction = store_action;
		}
	}

	id<MTLRenderCommandEncoder> metal_pass_encoder = [command_buffer_ptr->command_buffer renderCommandEncoderWithDescriptor: info];
	[info release];

	if (!metal_pass_encoder)
		return OPAL_METAL_ERROR;

	command_buffer_ptr->graphics_pass_encoder = metal_pass_encoder;

	if (barriers)
		metal_cmdGraphicsPassBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdGraphicsSetPipelineLayout(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(command_buffer);
	assert(pipeline_layout);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder != nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	Metal_PipelineLayout *pipeline_layout_ptr = (Metal_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)pipeline_layout);
	assert(pipeline_layout_ptr);

	command_buffer_ptr->pipeline_layout = pipeline_layout;
	command_buffer_ptr->vertex_binding_offset = pipeline_layout_ptr->vertex_binding_offset;

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdGraphicsSetPipeline(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_GraphicsPipeline pipeline)
{
	assert(this);
	assert(command_buffer);
	assert(pipeline);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder != nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	Metal_GraphicsPipeline *pipeline_ptr = (Metal_GraphicsPipeline *)opal_poolGetElement(&device_ptr->graphics_pipelines, (Opal_PoolHandle)pipeline);
	assert(pipeline_ptr);

	[command_buffer_ptr->graphics_pass_encoder setRenderPipelineState: pipeline_ptr->pipeline];
	[command_buffer_ptr->graphics_pass_encoder setDepthStencilState: pipeline_ptr->depth_stencil_state];
	[command_buffer_ptr->graphics_pass_encoder setFrontFacingWinding: pipeline_ptr->winding];
	[command_buffer_ptr->graphics_pass_encoder setCullMode: pipeline_ptr->cull_mode];

	command_buffer_ptr->primitive_type = pipeline_ptr->primitive_type;

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdGraphicsSetDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(command_buffer);
	assert(descriptor_set);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder != nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	Metal_DescriptorSet *descriptor_set_ptr = (Metal_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	Metal_DescriptorHeap *descriptor_heap_ptr = (Metal_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)descriptor_set_ptr->heap);
	assert(descriptor_heap_ptr);

	id<MTLBuffer> heap_buffer = descriptor_heap_ptr->buffer;
	uint64_t heap_offset = descriptor_set_ptr->buffer_offset;

	[command_buffer_ptr->graphics_pass_encoder setVertexBuffer: heap_buffer offset: heap_offset atIndex: index];
	[command_buffer_ptr->graphics_pass_encoder setFragmentBuffer: heap_buffer offset: heap_offset atIndex: index];

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdGraphicsSetDynamicDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder != nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	return metal_cmdSetDynamicDescriptorSet(device_ptr, command_buffer_ptr, descriptor_set, num_dynamic_offsets, dynamic_offsets, 1);
}

static Opal_Result metal_deviceCmdGraphicsSetVertexBuffers(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t first_index, uint32_t num_vertex_buffers, const Opal_VertexBufferView *vertex_buffers)
{
	assert(this);
	assert(command_buffer);
	assert(num_vertex_buffers == 0 || vertex_buffers);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder != nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	for (uint32_t i = 0; i < num_vertex_buffers; ++i)
	{
		Metal_Buffer *buffer_ptr = (Metal_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)vertex_buffers[i].buffer);
		assert(buffer_ptr);

		id<MTLBuffer> metal_buffer = buffer_ptr->buffer;
		uint64_t buffer_offset = vertex_buffers[i].offset;
		uint32_t buffer_binding = command_buffer_ptr->vertex_binding_offset + first_index + i;

		[command_buffer_ptr->graphics_pass_encoder setVertexBuffer: metal_buffer offset: buffer_offset atIndex: buffer_binding];
	}

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdGraphicsSetIndexBuffer(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_IndexBufferView index_buffer)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder != nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	assert(index_buffer.offset % 4 == 0);

	command_buffer_ptr->index_buffer_view = index_buffer;
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdGraphicsSetViewport(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_Viewport viewport)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder != nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	MTLViewport metal_viewport = {};
	metal_viewport.originX = viewport.x;
	metal_viewport.originY = viewport.y;
	metal_viewport.width = viewport.width;
	metal_viewport.height = viewport.height;
	metal_viewport.znear = viewport.min_depth;
	metal_viewport.zfar = viewport.max_depth;

	[command_buffer_ptr->graphics_pass_encoder setViewport: metal_viewport];
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdGraphicsSetScissor(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder != nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	MTLScissorRect metal_rect = {};
	metal_rect.x = x;
	metal_rect.y = y;
	metal_rect.width = width;
	metal_rect.height = height;

	[command_buffer_ptr->graphics_pass_encoder setScissorRect: metal_rect];
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdGraphicsDraw(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_vertices, uint32_t num_instances, uint32_t base_vertex, uint32_t base_instance)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder != nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	[command_buffer_ptr->graphics_pass_encoder
		drawPrimitives: command_buffer_ptr->primitive_type
		vertexStart: base_vertex
		vertexCount: num_vertices
		instanceCount: num_instances
		baseInstance: base_instance
	];
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdGraphicsDrawIndexed(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_indices, uint32_t num_instances, uint32_t base_index, int32_t vertex_offset, uint32_t base_instance)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder != nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	Opal_IndexBufferView index_buffer = command_buffer_ptr->index_buffer_view;
	assert(index_buffer.buffer);

	Metal_Buffer *index_buffer_ptr = (Metal_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)index_buffer.buffer);
	assert(index_buffer_ptr);

	[command_buffer_ptr->graphics_pass_encoder
		drawIndexedPrimitives: command_buffer_ptr->primitive_type
		indexCount: num_indices
		indexType: metal_helperToIndexType(index_buffer.format)
		indexBuffer: index_buffer_ptr->buffer
		indexBufferOffset: index_buffer.offset + base_index * metal_helperToIndexSize(index_buffer.format)
		instanceCount: num_instances
		baseVertex: vertex_offset
		baseInstance: base_instance
	];
	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdGraphicsMeshletDispatch(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_threadgroups_x, uint32_t num_threadgroups_y, uint32_t num_threadgroups_z)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(num_threadgroups_x);
	OPAL_UNUSED(num_threadgroups_y);
	OPAL_UNUSED(num_threadgroups_z);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCmdEndGraphicsPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder != nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	if (barriers)
		metal_cmdGraphicsPassBarrier(device_ptr, command_buffer_ptr, barriers);

	[command_buffer_ptr->graphics_pass_encoder endEncoding];
	command_buffer_ptr->graphics_pass_encoder = nil;

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdBeginComputePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	id<MTLComputeCommandEncoder> metal_pass_encoder = [command_buffer_ptr->command_buffer computeCommandEncoder];
	if (!metal_pass_encoder)
		return OPAL_METAL_ERROR;

	command_buffer_ptr->compute_pass_encoder = metal_pass_encoder;

	if (barriers)
		metal_cmdComputePassBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdComputeSetPipelineLayout(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(command_buffer);
	assert(pipeline_layout);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder != nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	Metal_PipelineLayout *pipeline_layout_ptr = (Metal_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)pipeline_layout);
	assert(pipeline_layout_ptr);

	command_buffer_ptr->pipeline_layout = pipeline_layout;

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdComputeSetPipeline(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_ComputePipeline pipeline)
{
	assert(this);
	assert(command_buffer);
	assert(pipeline);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder != nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	Metal_ComputePipeline *pipeline_ptr = (Metal_ComputePipeline *)opal_poolGetElement(&device_ptr->compute_pipelines, (Opal_PoolHandle)pipeline);
	assert(pipeline_ptr);

	[command_buffer_ptr->compute_pass_encoder setComputePipelineState: pipeline_ptr->pipeline];

	command_buffer_ptr->threadgroup_size = pipeline_ptr->threadgroup_size;

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdComputeSetDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(command_buffer);
	assert(descriptor_set);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder != nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	Metal_DescriptorSet *descriptor_set_ptr = (Metal_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	Metal_DescriptorHeap *descriptor_heap_ptr = (Metal_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)descriptor_set_ptr->heap);
	assert(descriptor_heap_ptr);

	id<MTLBuffer> heap_buffer = descriptor_heap_ptr->buffer;
	uint64_t heap_offset = descriptor_set_ptr->buffer_offset;

	[command_buffer_ptr->compute_pass_encoder setBuffer: heap_buffer offset: heap_offset atIndex: index];

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdComputeSetDynamicDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder != nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	return metal_cmdSetDynamicDescriptorSet(device_ptr, command_buffer_ptr, descriptor_set, num_dynamic_offsets, dynamic_offsets, 0);
}

static Opal_Result metal_deviceCmdComputeMemoryBarrier(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_MemoryBarrierDesc *barriers)
{
	assert(this);
	assert(command_buffer);
	assert(barriers);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder != nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	uint32_t num_resources = barriers->num_buffers + barriers->num_textures;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(id<MTLResource>) * num_resources);
	id<MTLResource> *resources = (id<MTLResource> *)(device_ptr->bump.data);

	num_resources = 0;
	for (uint32_t i = 0; i < barriers->num_buffers; ++i)
	{
		Metal_Buffer *buffer_ptr = (Metal_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)barriers->buffers[i]);
		assert(buffer_ptr);
		assert(buffer_ptr->buffer);

		resources[num_resources++] = buffer_ptr->buffer;
	}

	for (uint32_t i = 0; i < barriers->num_textures; ++i)
	{
		Metal_Texture *texture_ptr = (Metal_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)barriers->textures[i]);
		assert(texture_ptr);
		assert(texture_ptr->texture);

		resources[num_resources++] = texture_ptr->texture;
	}

	[command_buffer_ptr->compute_pass_encoder memoryBarrierWithResources: resources count: num_resources];

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdComputeDispatch(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_threadgroups_x, uint32_t num_threadgroups_y, uint32_t num_threadgroups_z)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder != nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);
	assert(command_buffer_ptr->threadgroup_size.width != 0);
	assert(command_buffer_ptr->threadgroup_size.height != 0);
	assert(command_buffer_ptr->threadgroup_size.depth != 0);

	MTLSize num_threadgroups = {0};
	num_threadgroups.width = num_threadgroups_x;
	num_threadgroups.height = num_threadgroups_y;
	num_threadgroups.depth = num_threadgroups_z;

	[command_buffer_ptr->compute_pass_encoder
		dispatchThreadgroups: num_threadgroups
		threadsPerThreadgroup: command_buffer_ptr->threadgroup_size];

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdEndComputePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder != nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	if (barriers)
		metal_cmdComputePassBarrier(device_ptr, command_buffer_ptr, barriers);

	[command_buffer_ptr->compute_pass_encoder endEncoding];
	command_buffer_ptr->compute_pass_encoder = nil;

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdBeginRaytracePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(barriers);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCmdRaytraceSetPipelineLayout(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(pipeline_layout);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCmdRaytraceSetPipeline(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_RaytracePipeline pipeline)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(pipeline);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCmdRaytraceSetDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(index);
	OPAL_UNUSED(descriptor_set);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCmdRaytraceSetDynamicDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(descriptor_set);
	OPAL_UNUSED(num_dynamic_offsets);
	OPAL_UNUSED(dynamic_offsets);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCmdRaytraceSetShaderBindingTable(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_ShaderBindingTable shader_binding_table)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(shader_binding_table);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCmdRaytraceMemoryBarrier(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_MemoryBarrierDesc *barriers)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(barriers);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCmdRaytraceDispatch(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t width, uint32_t height, uint32_t depth)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(width);
	OPAL_UNUSED(height);
	OPAL_UNUSED(depth);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCmdEndRaytracePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(barriers);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCmdBeginCopyPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	id<MTLBlitCommandEncoder> metal_pass_encoder = [command_buffer_ptr->command_buffer blitCommandEncoder];
	if (metal_pass_encoder == nil)
		return OPAL_METAL_ERROR;

	command_buffer_ptr->copy_pass_encoder = metal_pass_encoder;

	if (barriers)
		metal_cmdCopyPassBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdCopyBufferToBuffer(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_Buffer src_buffer, uint64_t src_offset, Opal_Buffer dst_buffer, uint64_t dst_offset, uint64_t size)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder != nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	Metal_Buffer *src_buffer_ptr = (Metal_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)src_buffer);
	assert(src_buffer_ptr);
	assert(src_buffer_ptr->buffer);

	Metal_Buffer *dst_buffer_ptr = (Metal_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)dst_buffer);
	assert(dst_buffer_ptr);
	assert(dst_buffer_ptr->buffer);

	[command_buffer_ptr->copy_pass_encoder
		copyFromBuffer: src_buffer_ptr->buffer
		sourceOffset: (NSUInteger)src_offset
		toBuffer: dst_buffer_ptr->buffer
		destinationOffset: (NSUInteger)dst_offset
		size: (NSUInteger)size];

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdCopyBufferToTexture(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_BufferTextureRegion src, Opal_TextureRegion dst, Opal_Extent3D size)
{
	assert(this);
	assert(command_buffer);
	assert(src.slice_size >= (uint64_t)src.row_size * src.num_rows);
	assert(dst.layer_count > 0);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder != nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	Metal_Buffer *src_buffer_ptr = (Metal_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)src.buffer);
	assert(src_buffer_ptr);
	assert(src_buffer_ptr->buffer);

	Metal_Texture *dst_texture_ptr = (Metal_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)dst.texture);
	assert(dst_texture_ptr);
	assert(dst_texture_ptr->texture);

	BOOL dst_volume = (dst_texture_ptr->texture.textureType == MTLTextureType3D);

	assert(dst.base_layer + dst.layer_count <= dst_texture_ptr->layer_count);
	assert(dst_volume || (dst.offset.z == 0 && size.depth == 1));

	NSUInteger slice_size = (NSUInteger)src.slice_size;
	MTLBlitOption options = metal_helperToBlitOption(dst_texture_ptr->opal_format, dst.plane);

	MTLSize src_size = {0};
	src_size.width = size.width;
	src_size.height = size.height;
	src_size.depth = size.depth;

	MTLOrigin dst_origin = {0};
	dst_origin.x = dst.offset.x;
	dst_origin.y = dst.offset.y;
	dst_origin.z = dst.offset.z;

	for (NSUInteger i = 0; i < dst.layer_count; ++i)
	{
		[command_buffer_ptr->copy_pass_encoder
			copyFromBuffer: src_buffer_ptr->buffer
			sourceOffset: (NSUInteger)src.offset + i * slice_size
			sourceBytesPerRow: (NSUInteger)src.row_size
			sourceBytesPerImage: dst_volume ? slice_size : 0
			sourceSize: src_size
			toTexture: dst_texture_ptr->texture
			destinationSlice: (NSUInteger)dst.base_layer + i
			destinationLevel: dst.mip
			destinationOrigin: dst_origin
			options: options];
	}

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdCopyTextureToBuffer(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_TextureRegion src, Opal_BufferTextureRegion dst, Opal_Extent3D size)
{
	assert(this);
	assert(command_buffer);
	assert(src.layer_count > 0);
	assert(dst.slice_size >= (uint64_t)dst.row_size * dst.num_rows);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder != nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	Metal_Texture *src_texture_ptr = (Metal_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)src.texture);
	assert(src_texture_ptr);
	assert(src_texture_ptr->texture);

	Metal_Buffer *dst_buffer_ptr = (Metal_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)dst.buffer);
	assert(dst_buffer_ptr);
	assert(dst_buffer_ptr->buffer);

	BOOL src_volume = (src_texture_ptr->texture.textureType == MTLTextureType3D);

	assert(src.base_layer + src.layer_count <= src_texture_ptr->layer_count);
	assert(src_volume || (src.offset.z == 0 && size.depth == 1));

	NSUInteger slice_size = (NSUInteger)dst.slice_size;
	MTLBlitOption options = metal_helperToBlitOption(src_texture_ptr->opal_format, src.plane);

	MTLSize src_size = {0};
	src_size.width = size.width;
	src_size.height = size.height;
	src_size.depth = size.depth;

	MTLOrigin src_origin = {0};
	src_origin.x = src.offset.x;
	src_origin.y = src.offset.y;
	src_origin.z = src.offset.z;

	for (NSUInteger i = 0; i < src.layer_count; ++i)
	{
		[command_buffer_ptr->copy_pass_encoder
			copyFromTexture: src_texture_ptr->texture
			sourceSlice: (NSUInteger)src.base_layer + i
			sourceLevel: src.mip
			sourceOrigin: src_origin
			sourceSize: src_size
			toBuffer: dst_buffer_ptr->buffer
			destinationOffset: (NSUInteger)dst.offset + i * slice_size
			destinationBytesPerRow: (NSUInteger)dst.row_size
			destinationBytesPerImage: src_volume ? slice_size : 0
			options: options];
	}

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdCopyTextureToTexture(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_TextureRegion src, Opal_TextureRegion dst, Opal_Extent3D size)
{
	assert(this);
	assert(command_buffer);
	assert(src.plane == 0);
	assert(src.layer_count > 0);
	assert(dst.plane == 0);
	assert(dst.layer_count > 0);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder != nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	Metal_Texture *src_texture_ptr = (Metal_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)src.texture);
	assert(src_texture_ptr);
	assert(src_texture_ptr->texture);

	Metal_Texture *dst_texture_ptr = (Metal_Texture *)opal_poolGetElement(&device_ptr->textures, (Opal_PoolHandle)dst.texture);
	assert(dst_texture_ptr);
	assert(dst_texture_ptr->texture);
	assert(opal_formatGetPlaneCount(src_texture_ptr->opal_format) == opal_formatGetPlaneCount(dst_texture_ptr->opal_format));

	BOOL src_volume = (src_texture_ptr->texture.textureType == MTLTextureType3D);
	BOOL dst_volume = (dst_texture_ptr->texture.textureType == MTLTextureType3D);

	assert(src.base_layer + src.layer_count <= src_texture_ptr->layer_count);
	assert(src_volume || src.offset.z == 0);
	assert(dst.base_layer + dst.layer_count <= dst_texture_ptr->layer_count);
	assert(dst_volume || dst.offset.z == 0);
	assert(src_volume || dst_volume || size.depth == 1);
	assert((src_volume ? size.depth : src.layer_count) == (dst_volume ? size.depth : dst.layer_count));

	NSUInteger src_slice = src.base_layer;
	NSUInteger dst_slice = dst.base_layer;

	MTLOrigin src_origin = {0};
	src_origin.x = src.offset.x;
	src_origin.y = src.offset.y;
	src_origin.z = src.offset.z;

	MTLOrigin dst_origin = {0};
	dst_origin.x = dst.offset.x;
	dst_origin.y = dst.offset.y;
	dst_origin.z = dst.offset.z;

	MTLSize src_size = {0};
	src_size.width = size.width;
	src_size.height = size.height;
	src_size.depth = size.depth;

	if (src_volume && dst_volume)
	{
		[command_buffer_ptr->copy_pass_encoder
			copyFromTexture: src_texture_ptr->texture
			sourceSlice: src_slice
			sourceLevel: src.mip
			sourceOrigin: src_origin
			sourceSize: src_size
			toTexture: dst_texture_ptr->texture
			destinationSlice: dst_slice
			destinationLevel: dst.mip
			destinationOrigin: dst_origin];

		return OPAL_SUCCESS;
	}

	NSUInteger num_images = src_volume ? dst.layer_count : src.layer_count;
	src_size.depth = 1;

	for (NSUInteger i = 0; i < num_images; ++i)
	{
		[command_buffer_ptr->copy_pass_encoder
			copyFromTexture: src_texture_ptr->texture
			sourceSlice: src_slice
			sourceLevel: src.mip
			sourceOrigin: src_origin
			sourceSize: src_size
			toTexture: dst_texture_ptr->texture
			destinationSlice: dst_slice
			destinationLevel: dst.mip
			destinationOrigin: dst_origin];

		src_slice += !src_volume;
		src_origin.z += src_volume;

		dst_slice += !dst_volume;
		dst_origin.z += dst_volume;
	}

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdEndCopyPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder != nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	if (barriers)
		metal_cmdCopyPassBarrier(device_ptr, command_buffer_ptr, barriers);

	[command_buffer_ptr->copy_pass_encoder endEncoding];
	command_buffer_ptr->copy_pass_encoder = nil;

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdBeginAccelerationStructurePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder == nil);

	id<MTLAccelerationStructureCommandEncoder> metal_pass_encoder = [command_buffer_ptr->command_buffer accelerationStructureCommandEncoder];
	if (metal_pass_encoder == nil)
		return OPAL_METAL_ERROR;

	command_buffer_ptr->acceleration_structure_pass_encoder = metal_pass_encoder;

	if (barriers)
		metal_cmdAccelerationStructurePassBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdAccelerationStructureBuild(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_AccelerationStructureBuildDesc *desc)
{
	assert(this);
	assert(command_buffer);
	assert(desc);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder != nil);

	const Metal_AccelerationStructure *dst_acceleration_structure_ptr = opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)desc->dst_acceleration_structure);
	assert(dst_acceleration_structure_ptr);

	const Metal_Buffer *scratch_buffer_ptr = opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)desc->scratch_buffer.buffer);
	assert(scratch_buffer_ptr);

	const Metal_AccelerationStructure *src_acceleration_structure_ptr = NULL;
	if (desc->src_acceleration_structure)
	{
		src_acceleration_structure_ptr = opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)desc->src_acceleration_structure);
		assert(src_acceleration_structure_ptr);
	}

	MTLAccelerationStructureDescriptor *build_desc = NULL;

	if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL)
	{
		uint32_t num_entries = desc->input.bottom_level.num_geometries;
		MTLPrimitiveAccelerationStructureDescriptor *blas_desc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];

		NSMutableArray<MTLAccelerationStructureGeometryDescriptor*>* geometries = [NSMutableArray arrayWithCapacity: num_entries];

		for (uint32_t i = 0; i < num_entries; ++i)
		{
			const Opal_AccelerationStructureGeometry *opal_geometry = &desc->input.bottom_level.geometries[i];

			bool opaque =  (opal_geometry->flags & OPAL_ACCELERATION_STRUCTURE_GEOMETRY_FLAGS_OPAQUE) != 0;
			bool allowDuplicateIntersections = (opal_geometry->flags & OPAL_ACCELERATION_STRUCTURE_GEOMETRY_FLAGS_NO_DUPLICATE_ANYHIT) == 0;

			if (opal_geometry->type == OPAL_ACCELERATION_STRUCTURE_GEOMETRY_TYPE_TRIANGLES)
			{
				const Opal_AccelerationStructureGeometryDataTriangles *opal_triangles = &opal_geometry->data.triangles;
				MTLAccelerationStructureTriangleGeometryDescriptor *triangles = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];

				const Metal_Buffer *vertex_buffer_ptr = opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)opal_triangles->vertex_buffer.buffer);
				assert(vertex_buffer_ptr);

				triangles.opaque = opaque;
				triangles.allowDuplicateIntersectionFunctionInvocation = allowDuplicateIntersections;

				triangles.vertexFormat = metal_helperToAttributeFormat(opal_triangles->vertex_format);
				triangles.vertexBuffer = vertex_buffer_ptr->buffer;
				triangles.vertexBufferOffset = opal_triangles->vertex_buffer.offset;
				triangles.vertexStride = opal_triangles->vertex_stride;

				if (opal_triangles->index_buffer.buffer != OPAL_NULL_HANDLE)
				{
					const Metal_Buffer *index_buffer_ptr = opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)opal_triangles->index_buffer.buffer);
					assert(index_buffer_ptr);

					triangles.indexType = metal_helperToIndexType(opal_triangles->index_format);
					triangles.indexBuffer = index_buffer_ptr->buffer;
					triangles.indexBufferOffset = opal_triangles->index_buffer.offset;

					triangles.triangleCount = opal_triangles->num_indices / 3;
				}
				else
					triangles.triangleCount = opal_triangles->num_vertices / 3;

				[geometries addObject: triangles];
			}
			else if (opal_geometry->type == OPAL_ACCELERATION_STRUCTURE_GEOMETRY_TYPE_AABBS)
			{
				const Opal_AccelerationStructureGeometryDataAABBs *opal_aabbs = &opal_geometry->data.aabbs;
				MTLAccelerationStructureBoundingBoxGeometryDescriptor *aabbs = [MTLAccelerationStructureBoundingBoxGeometryDescriptor descriptor];

				Metal_Buffer *entries_buffer_ptr = opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)opal_aabbs->entries_buffer.buffer);
				assert(entries_buffer_ptr);

				aabbs.opaque = opaque;
				aabbs.allowDuplicateIntersectionFunctionInvocation = allowDuplicateIntersections;

				aabbs.boundingBoxCount = opal_aabbs->num_entries;
				aabbs.boundingBoxBuffer = entries_buffer_ptr->buffer;
				aabbs.boundingBoxBufferOffset = opal_aabbs->entries_buffer.offset;
				aabbs.boundingBoxStride = opal_aabbs->stride;

				[geometries addObject: aabbs];
			}
			else
				assert(0);
		}

		blas_desc.geometryDescriptors = geometries;
		build_desc = blas_desc;
	}
	else if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL)
	{
		const Opal_AccelerationStructureBuildInputTopLevel *input = &desc->input.top_level;

		Metal_Buffer *instances_buffer_ptr = opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)input->instance_buffer.buffer);
		assert(instances_buffer_ptr);

		MTLInstanceAccelerationStructureDescriptor *tlas_desc = [MTLInstanceAccelerationStructureDescriptor descriptor];
		tlas_desc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
		tlas_desc.instanceDescriptorBuffer = instances_buffer_ptr->buffer;
		tlas_desc.instanceDescriptorBufferOffset = input->instance_buffer.offset;
		tlas_desc.instanceDescriptorStride = sizeof(MTLIndirectAccelerationStructureInstanceDescriptor);
		tlas_desc.instanceCount = input->num_instances;

		build_desc = tlas_desc;
	}

	assert(build_desc);

	switch (desc->build_mode)
	{
		case OPAL_ACCELERATION_STRUCTURE_BUILD_MODE_BUILD:
		{
			[command_buffer_ptr->acceleration_structure_pass_encoder
				buildAccelerationStructure: dst_acceleration_structure_ptr->acceleration_structure
				descriptor: build_desc
				scratchBuffer: scratch_buffer_ptr->buffer
				scratchBufferOffset: desc->scratch_buffer.offset
			];
		}
		break;

		case OPAL_ACCELERATION_STRUCTURE_BUILD_MODE_UPDATE:
		{
			[command_buffer_ptr->acceleration_structure_pass_encoder
				refitAccelerationStructure: src_acceleration_structure_ptr->acceleration_structure
				descriptor: build_desc
				destination: dst_acceleration_structure_ptr->acceleration_structure
				scratchBuffer: scratch_buffer_ptr->buffer
				scratchBufferOffset: desc->scratch_buffer.offset
			];
		}
		break;

		default: assert(0); return OPAL_METAL_ERROR;
	}

	return OPAL_SUCCESS;
}

static Opal_Result metal_deviceCmdAccelerationStructureCopy(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_AccelerationStructureCopyDesc *desc)
{
	OPAL_UNUSED(this);
	OPAL_UNUSED(command_buffer);
	OPAL_UNUSED(desc);

	return OPAL_NOT_SUPPORTED;
}

static Opal_Result metal_deviceCmdEndAccelerationStructurePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Metal_Device *device_ptr = (Metal_Device *)this;

	Metal_CommandBuffer *command_buffer_ptr = (Metal_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->command_buffer);
	assert(command_buffer_ptr->graphics_pass_encoder == nil);
	assert(command_buffer_ptr->compute_pass_encoder == nil);
	assert(command_buffer_ptr->copy_pass_encoder == nil);
	assert(command_buffer_ptr->acceleration_structure_pass_encoder != nil);

	if (barriers)
		metal_cmdAccelerationStructurePassBarrier(device_ptr, command_buffer_ptr, barriers);

	[command_buffer_ptr->acceleration_structure_pass_encoder endEncoding];
	command_buffer_ptr->acceleration_structure_pass_encoder = nil;

	return OPAL_SUCCESS;
}

/*
 */
static Opal_DeviceTable device_vtbl =
{
	metal_deviceGetInfo,
	metal_deviceGetQueue,
	metal_deviceGetAccelerationStructurePrebuildInfo,
	metal_deviceGetBufferTextureLayout,
	metal_deviceGetSupportedSurfaceFormats,
	metal_deviceGetSupportedPresentModes,
	metal_deviceGetPreferredSurfaceFormat,
	metal_deviceGetPreferredSurfacePresentMode,

	metal_deviceCreateSemaphore,
	metal_deviceCreateFence,
	metal_deviceCreateBuffer,
	metal_deviceCreateTexture,
	metal_deviceCreateTextureView,
	metal_deviceCreateSampler,
	metal_deviceCreateAccelerationStructure,
	metal_deviceCreateShaderBindingTable,
	metal_deviceCreateCommandAllocator,
	metal_deviceCreateCommandBuffer,
	metal_deviceCreateShader,
	metal_deviceCreateDescriptorHeap,
	metal_deviceCreateDescriptorSetLayout,
	metal_deviceCreatePipelineLayout,
	metal_deviceCreateGraphicsPipeline,
	metal_deviceCreateMeshletPipeline,
	metal_deviceCreateComputePipeline,
	metal_deviceCreateRaytracePipeline,
	metal_deviceCreateSwapchain,

	metal_deviceDestroySemaphore,
	metal_deviceDestroyFence,
	metal_deviceDestroyBuffer,
	metal_deviceDestroyTexture,
	metal_deviceDestroyTextureView,
	metal_deviceDestroySampler,
	metal_deviceDestroyAccelerationStructure,
	metal_deviceDestroyShaderBindingTable,
	metal_deviceDestroyCommandAllocator,
	metal_deviceDestroyCommandBuffer,
	metal_deviceDestroyShader,
	metal_deviceDestroyDescriptorHeap,
	metal_deviceDestroyDescriptorSetLayout,
	metal_deviceDestroyPipelineLayout,
	metal_deviceDestroyGraphicsPipeline,
	metal_deviceDestroyComputePipeline,
	metal_deviceDestroyRaytracePipeline,
	metal_deviceDestroySwapchain,
	metal_deviceDestroy,

	metal_deviceBuildShaderBindingTable,
	metal_deviceBuildAccelerationStructureInstanceBuffer,
	metal_deviceResetCommandAllocator,
	metal_deviceAllocateDescriptorSet,
	metal_deviceFreeDescriptorSet,
	metal_deviceMapBuffer,
	metal_deviceUnmapBuffer,
	metal_deviceWriteBuffer,
	metal_deviceUpdateDescriptorSet,
	metal_deviceBeginCommandBuffer,
	metal_deviceEndCommandBuffer,
	metal_deviceQuerySemaphore,
	metal_deviceSignalSemaphore,
	metal_deviceWaitSemaphore,
	metal_deviceWaitQueue,
	metal_deviceWaitIdle,
	metal_deviceSubmit,
	metal_deviceAcquire,
	metal_devicePresent,

	metal_deviceCmdSetDescriptorHeap,

	metal_deviceCmdBeginGraphicsPass,
	metal_deviceCmdGraphicsSetPipelineLayout,
	metal_deviceCmdGraphicsSetPipeline,
	metal_deviceCmdGraphicsSetDescriptorSet,
	metal_deviceCmdGraphicsSetDynamicDescriptorSet,
	metal_deviceCmdGraphicsSetVertexBuffers,
	metal_deviceCmdGraphicsSetIndexBuffer,
	metal_deviceCmdGraphicsSetViewport,
	metal_deviceCmdGraphicsSetScissor,
	metal_deviceCmdGraphicsDraw,
	metal_deviceCmdGraphicsDrawIndexed,
	metal_deviceCmdGraphicsMeshletDispatch,
	metal_deviceCmdEndGraphicsPass,

	metal_deviceCmdBeginComputePass,
	metal_deviceCmdComputeSetPipelineLayout,
	metal_deviceCmdComputeSetPipeline,
	metal_deviceCmdComputeSetDescriptorSet,
	metal_deviceCmdComputeSetDynamicDescriptorSet,
	metal_deviceCmdComputeMemoryBarrier,
	metal_deviceCmdComputeDispatch,
	metal_deviceCmdEndComputePass,

	metal_deviceCmdBeginRaytracePass,
	metal_deviceCmdRaytraceSetPipelineLayout,
	metal_deviceCmdRaytraceSetPipeline,
	metal_deviceCmdRaytraceSetDescriptorSet,
	metal_deviceCmdRaytraceSetDynamicDescriptorSet,
	metal_deviceCmdRaytraceSetShaderBindingTable,
	metal_deviceCmdRaytraceMemoryBarrier,
	metal_deviceCmdRaytraceDispatch,
	metal_deviceCmdEndRaytracePass,

	metal_deviceCmdBeginCopyPass,
	metal_deviceCmdCopyBufferToBuffer,
	metal_deviceCmdCopyBufferToTexture,
	metal_deviceCmdCopyTextureToBuffer,
	metal_deviceCmdCopyTextureToTexture,
	metal_deviceCmdEndCopyPass,

	metal_deviceCmdBeginAccelerationStructurePass,
	metal_deviceCmdAccelerationStructureBuild,
	metal_deviceCmdAccelerationStructureCopy,
	metal_deviceCmdEndAccelerationStructurePass,
};

/*
 */
Opal_Result metal_opalGetDeviceTable(Opal_DeviceTable *device_table)
{
	assert(device_table);

	memcpy(device_table, &device_vtbl, sizeof(Opal_DeviceTable));
	return OPAL_SUCCESS;
}

Opal_Result metal_deviceInitialize(Metal_Device *device_ptr, Metal_Instance *instance_ptr, id<MTLDevice> metal_device)
{
	assert(instance_ptr);
	assert(device_ptr);

	// vtable
	device_ptr->vtbl = &device_vtbl;

	// data
	device_ptr->instance = instance_ptr;
	device_ptr->device = metal_device;

	// max dynamic descriptors
	Opal_DeviceInfo info = {0};
	metal_helperFillDeviceInfo(metal_device, &info);

	device_ptr->max_dynamic_uniform_buffers = info.limits.max_dynamic_uniform_buffers;
	device_ptr->max_dynamic_storage_buffers = info.limits.max_dynamic_storage_buffers;

	// allocator
	Opal_Result result = metal_allocatorInitialize(device_ptr, instance_ptr->heap_size, instance_ptr->max_heap_allocations, instance_ptr->max_heaps);
	assert(result == OPAL_SUCCESS);

	// device engine info
	result = metal_helperFillDeviceEnginesInfo(&device_ptr->device_engines_info);
	assert(result == OPAL_SUCCESS);

	// bump
	opal_bumpInitialize(&device_ptr->bump, 256);

	// pools
	opal_poolInitialize(&device_ptr->queues, sizeof(Metal_Queue), 32);
	opal_poolInitialize(&device_ptr->semaphores, sizeof(Metal_Semaphore), 32);
	opal_poolInitialize(&device_ptr->fences, sizeof(Metal_Fence), 32);
	opal_poolInitialize(&device_ptr->buffers, sizeof(Metal_Buffer), 32);
	opal_poolInitialize(&device_ptr->textures, sizeof(Metal_Texture), 32);
	opal_poolInitialize(&device_ptr->texture_views, sizeof(Metal_TextureView), 32);
	opal_poolInitialize(&device_ptr->samplers, sizeof(Metal_Sampler), 32);
	opal_poolInitialize(&device_ptr->acceleration_structures, sizeof(Metal_AccelerationStructure), 32);
	opal_poolInitialize(&device_ptr->command_allocators, sizeof(Metal_CommandAllocator), 32);
	opal_poolInitialize(&device_ptr->command_buffers, sizeof(Metal_CommandBuffer), 32);
	opal_poolInitialize(&device_ptr->shaders, sizeof(Metal_Shader), 32);
	opal_poolInitialize(&device_ptr->descriptor_heaps, sizeof(Metal_DescriptorHeap), 32);
	opal_poolInitialize(&device_ptr->descriptor_set_layouts, sizeof(Metal_DescriptorSetLayout), 32);
	opal_poolInitialize(&device_ptr->descriptor_sets, sizeof(Metal_DescriptorSet), 32);
	opal_poolInitialize(&device_ptr->pipeline_layouts, sizeof(Metal_PipelineLayout), 32);
	opal_poolInitialize(&device_ptr->graphics_pipelines, sizeof(Metal_GraphicsPipeline), 32);
	opal_poolInitialize(&device_ptr->compute_pipelines, sizeof(Metal_ComputePipeline), 32);
	opal_poolInitialize(&device_ptr->swapchains, sizeof(Metal_Swapchain), 32);

	@autoreleasepool
	{
		// queues
		const Metal_DeviceEnginesInfo *engines_info = &device_ptr->device_engines_info;

		for (uint32_t i = 0; i < OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX; ++i)
		{
			uint32_t queue_count = engines_info->queue_counts[i];

			Metal_Queue queue = {0};

			Opal_Queue *queue_handles = (Opal_Queue *)malloc(sizeof(Opal_Queue) * queue_count);

			for (uint32_t j = 0; j < queue_count; j++)
			{
				queue.queue = [[device_ptr->device newCommandQueue] retain];
				assert(queue.queue);

				[queue.queue addResidencySet: device_ptr->allocator.residency_set];
				queue_handles[j] = (Opal_Queue)opal_poolAddElement(&device_ptr->queues, &queue);
			}

			device_ptr->queue_handles[i] = queue_handles;
		}

		// loss token
		NSProgress *loss_token = [[NSProgress alloc] initWithParent: nil userInfo: nil];
		assert(loss_token);

		device_ptr->loss_token = loss_token;

		// lost handler
		Opal_InstanceDebugMessageCallback callback = device_ptr->instance->callbacks.debug_message;
		device_ptr->device_lost_handler = [^(id<MTLCommandBuffer> buffer)
		{
			NSError *error = buffer.error;
			if (error.code != MTLCommandBufferErrorAccessRevoked)
				return;

			@synchronized (loss_token)
			{
				if (loss_token.cancelled)
					return;

				[loss_token cancel];
			}

			if (!callback.function)
				return;

			@autoreleasepool
			{
				Opal_DebugMessage message = {0};
				message.severity = OPAL_DEBUG_MESSAGE_SEVERITY_ERROR;
				message.type = OPAL_DEBUG_MESSAGE_TYPE_GENERAL;
				message.id = (int32_t)error.code;
				message.id_name = "device lost";
				message.text = error.localizedDescription.UTF8String;
				callback.function(&message, callback.user_data);
			}
		} copy];

		assert(device_ptr->device_lost_handler);
	}

	return OPAL_SUCCESS;
}
