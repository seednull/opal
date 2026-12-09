#include "vulkan_internal.h"
#include "common/intrinsics.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/*
 */
static uint32_t vulkan_memory_required_flags[] =
{
	VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
	VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
	VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
	VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
};

static uint32_t vulkan_memory_preferred_flags[] =
{
	0,
	VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
	0,
	VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
};

static uint32_t vulkan_memory_not_preferred_flags[] =
{
	VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
	VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
	VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
	0,
};

/*
 */
static Opal_Result vulkan_deviceDestroySwapchain(Opal_Device this, Opal_Swapchain swapchain);
static Opal_Result vulkan_deviceMapBuffer(Opal_Device this, Opal_Buffer buffer, void **ptr);
static Opal_Result vulkan_deviceUnmapBuffer(Opal_Device this, Opal_Buffer buffer);
static Opal_Result vulkan_deviceFreeDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set);
static Opal_Result vulkan_deviceUpdateDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set, uint32_t num_entries, const Opal_DescriptorSetEntry *entries);

/*
 */
static int vulkan_compareBindings(const void *b0, const void *b1)
{
	uint32_t binding0 = ((const VkDescriptorSetLayoutBinding *)b0)->binding;
	uint32_t binding1 = ((const VkDescriptorSetLayoutBinding *)b1)->binding;

	return (binding0 > binding1) - (binding0 < binding1);
}

static void vulkan_reportDeviceFault(Vulkan_Device *device_ptr)
{
	Opal_InstanceDebugMessageCallback callback = device_ptr->instance->callbacks.debug_message;
	if (callback.function == NULL || device_ptr->vk.vkGetDeviceFaultInfoEXT == NULL)
		return;

	VkDeviceFaultCountsEXT counts = {0};
	counts.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT;
	if (device_ptr->vk.vkGetDeviceFaultInfoEXT(device_ptr->device, &counts, NULL) != VK_SUCCESS)
		return;

	opal_bumpReset(&device_ptr->bump);

	uint64_t address_size = (uint64_t)counts.addressInfoCount * sizeof(VkDeviceFaultAddressInfoEXT);
	uint64_t size = address_size + (uint64_t)counts.vendorInfoCount * sizeof(VkDeviceFaultVendorInfoEXT);
	if (size > UINT32_MAX)
		return;

	opal_bumpAlloc(&device_ptr->bump, (uint32_t)size);

	VkDeviceFaultInfoEXT info = {0};
	info.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT;
	info.pAddressInfos = (VkDeviceFaultAddressInfoEXT *)device_ptr->bump.data;
	info.pVendorInfos = (VkDeviceFaultVendorInfoEXT *)(device_ptr->bump.data + (uint32_t)address_size);

	VkResult result = device_ptr->vk.vkGetDeviceFaultInfoEXT(device_ptr->device, &counts, &info);
	if (result != VK_SUCCESS && result != VK_INCOMPLETE)
		return;

	Opal_DebugMessage message = {0};
	message.severity = OPAL_DEBUG_MESSAGE_SEVERITY_ERROR;
	message.type = OPAL_DEBUG_MESSAGE_TYPE_GENERAL;
	message.id = VK_ERROR_DEVICE_LOST;
	message.id_name = "device lost";
	message.text = info.description;

	callback.function(&message, callback.user_data);

	char text[VK_MAX_DESCRIPTION_SIZE + 64];
	message.text = text;

	for (uint32_t i = 0; i < counts.addressInfoCount; ++i)
	{
		const VkDeviceFaultAddressInfoEXT *address = &info.pAddressInfos[i];
		message.id = (int32_t)address->addressType;

		unsigned long long reported_address = address->reportedAddress;
		unsigned long long precision = address->addressPrecision;

		snprintf(text, sizeof(text), "GPU address 0x%llx (precision 0x%llx)", reported_address, precision);
		callback.function(&message, callback.user_data);
	}

	message.id = VK_ERROR_DEVICE_LOST;
	for (uint32_t i = 0; i < counts.vendorInfoCount; ++i)
	{
		const VkDeviceFaultVendorInfoEXT *vendor = &info.pVendorInfos[i];

		unsigned long long fault_code = vendor->vendorFaultCode;
		unsigned long long fault_data = vendor->vendorFaultData;

		snprintf(text, sizeof(text), "%s [code 0x%llx, data 0x%llx]", vendor->description, fault_code, fault_data);
		callback.function(&message, callback.user_data);
	}
}

static Opal_Result vulkan_checkResult(Vulkan_Device *device_ptr, VkResult result)
{
	assert(device_ptr);

	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	switch (result)
	{
		case VK_SUCCESS:
		case VK_SUBOPTIMAL_KHR:
			return OPAL_SUCCESS;

		case VK_TIMEOUT:
		case VK_NOT_READY:
			return OPAL_WAIT_TIMEOUT;

		case VK_ERROR_OUT_OF_DATE_KHR:
			return OPAL_SWAPCHAIN_OUT_OF_DATE;

		case VK_ERROR_DEVICE_LOST:
			device_ptr->lost = VK_TRUE;

			vulkan_reportDeviceFault(device_ptr);
			return OPAL_DEVICE_LOST;

		default:
			return OPAL_VULKAN_ERROR;
	}
}

static Opal_Result vulkan_buildSwapchain(Vulkan_Device *device_ptr, const Opal_SwapchainDesc *desc, VkSwapchainKHR old_swapchain, Vulkan_Swapchain *swapchain_ptr)
{
	assert(device_ptr);
	assert(desc);
	assert(desc->surface);
	assert(swapchain_ptr);

	Vulkan_Instance *instance_ptr = device_ptr->instance;
	VkPhysicalDevice vulkan_physical_device = device_ptr->physical_device;
	VkDevice vulkan_device = device_ptr->device;

	// surface
	Vulkan_Surface *surface_ptr = (Vulkan_Surface *)opal_poolGetElement(&instance_ptr->surfaces, (Opal_PoolHandle)desc->surface);
	assert(surface_ptr);

	VkSurfaceKHR vulkan_surface = surface_ptr->surface;
	VkSwapchainKHR vulkan_swapchain = VK_NULL_HANDLE;

	// surface capabilities
	VkSurfaceCapabilitiesKHR surface_capabilities = {0};
	VkResult vulkan_result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vulkan_physical_device, vulkan_surface, &surface_capabilities);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	uint32_t num_images = surface_capabilities.minImageCount + 1;

	if (surface_capabilities.maxImageCount > 0)
		num_images = min(num_images, surface_capabilities.maxImageCount);

	VkExtent2D extent = surface_capabilities.currentExtent;

	if (extent.width == 0xFFFFFFFF || extent.height == 0xFFFFFFFF)
		extent = surface_capabilities.minImageExtent;

	// a minimized window has no size to draw at
	if (extent.width == 0 || extent.height == 0)
		return OPAL_SURFACE_NOT_DRAWABLE;

	// surface present queue
	Vulkan_Queue *queue_ptr = (Vulkan_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)desc->queue);
	assert(queue_ptr);
	
	VkBool32 present_supported = VK_FALSE;
	vulkan_result = vkGetPhysicalDeviceSurfaceSupportKHR(vulkan_physical_device, queue_ptr->family_index, vulkan_surface, &present_supported);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	if (present_supported == VK_FALSE)
		return OPAL_SWAPCHAIN_PRESENT_NOT_SUPPORTED;

	// surface present mode
	uint32_t num_present_modes = 0;
	vulkan_result = vkGetPhysicalDeviceSurfacePresentModesKHR(vulkan_physical_device, vulkan_surface, &num_present_modes, NULL);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(VkPresentModeKHR) * num_present_modes);

	VkPresentModeKHR *present_modes = (VkPresentModeKHR *)device_ptr->bump.data;
	vulkan_result = vkGetPhysicalDeviceSurfacePresentModesKHR(vulkan_physical_device, vulkan_surface, &num_present_modes, present_modes);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	VkPresentModeKHR wanted_present_mode = vulkan_helperToPresentMode(desc->mode);
	VkBool32 found_present_mode = VK_FALSE;

	for (uint32_t i = 0; i < num_present_modes; ++i)
	{
		if (present_modes[i] == wanted_present_mode)
		{
			found_present_mode = VK_TRUE;
			break;
		}
	}

	if (found_present_mode == VK_FALSE)
		return OPAL_SWAPCHAIN_PRESENT_MODE_NOT_SUPPORTED;

	// surface formats
	uint32_t num_surface_formats = 0;
	vulkan_result = vkGetPhysicalDeviceSurfaceFormatsKHR(vulkan_physical_device, vulkan_surface, &num_surface_formats, NULL);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(VkSurfaceFormatKHR) * num_surface_formats);

	VkSurfaceFormatKHR *surface_formats = (VkSurfaceFormatKHR *)device_ptr->bump.data;
	vulkan_result = vkGetPhysicalDeviceSurfaceFormatsKHR(vulkan_physical_device, vulkan_surface, &num_surface_formats, surface_formats);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	VkFormat wanted_format = vulkan_helperToImageFormat(desc->format.texture_format);
	VkColorSpaceKHR wanted_color_space = vulkan_helperToColorSpace(desc->format.color_space);

	VkBool32 found_format = VK_FALSE;
	VkBool32 found_color_space = VK_FALSE;

	for (uint32_t i = 0; i < num_surface_formats; ++i)
	{
		if (surface_formats[i].format == wanted_format)
			found_format = VK_TRUE;

		if (surface_formats[i].colorSpace == wanted_color_space)
			found_color_space = VK_TRUE;
		
		if (found_format && found_color_space)
			break;
	}

	if (found_format == VK_FALSE)
		return OPAL_SWAPCHAIN_FORMAT_NOT_SUPPORTED;

	if (found_color_space == VK_FALSE)
		return OPAL_SWAPCHAIN_COLOR_SPACE_NOT_SUPPORTED;

	// swap chain
	VkSwapchainCreateInfoKHR swapchain_info = {0};
	swapchain_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
	swapchain_info.surface = vulkan_surface;
	swapchain_info.minImageCount = num_images;
	swapchain_info.imageFormat = wanted_format;
	swapchain_info.imageColorSpace = wanted_color_space;
	swapchain_info.imageExtent = extent;
	swapchain_info.imageArrayLayers = 1;
	swapchain_info.imageUsage = vulkan_helperToImageUsage(desc->usage, desc->format.texture_format);
	swapchain_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	swapchain_info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
	swapchain_info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	swapchain_info.presentMode = wanted_present_mode;
	swapchain_info.oldSwapchain = old_swapchain;

	vulkan_result = device_ptr->vk.vkCreateSwapchainKHR(vulkan_device, &swapchain_info, NULL, &vulkan_swapchain);
	if (vulkan_result != VK_SUCCESS)
		return vulkan_checkResult(device_ptr, vulkan_result);

	// images
	vulkan_result = device_ptr->vk.vkGetSwapchainImagesKHR(vulkan_device, vulkan_swapchain, &num_images, NULL);
	if (vulkan_result != VK_SUCCESS)
	{
		device_ptr->vk.vkDestroySwapchainKHR(vulkan_device, vulkan_swapchain, NULL);
		return OPAL_VULKAN_ERROR;
	}

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(VkImage) * num_images);

	VkImage *vulkan_images = (VkImage *)device_ptr->bump.data;
	vulkan_result = device_ptr->vk.vkGetSwapchainImagesKHR(vulkan_device, vulkan_swapchain, &num_images, vulkan_images);
	if (vulkan_result != VK_SUCCESS)
	{
		device_ptr->vk.vkDestroySwapchainKHR(vulkan_device, vulkan_swapchain, NULL);
		return OPAL_VULKAN_ERROR;
	}

	// semaphores & image views
	VkSemaphore *vulkan_acquire_semaphores = (VkSemaphore *)malloc(sizeof(VkSemaphore) * num_images);
	memset(vulkan_acquire_semaphores, 0, sizeof(VkSemaphore) * num_images);

	VkSemaphore *vulkan_present_semaphores = (VkSemaphore *)malloc(sizeof(VkSemaphore) * num_images);
	memset(vulkan_present_semaphores, 0, sizeof(VkSemaphore) * num_images);

	Opal_Texture *textures = (Opal_Texture *)malloc(sizeof(Opal_Texture) * num_images);
	memset(textures, OPAL_NULL_HANDLE, sizeof(Opal_Texture) * num_images);

	Opal_TextureView *texture_views = (Opal_TextureView *)malloc(sizeof(Opal_TextureView) * num_images);
	memset(texture_views, OPAL_NULL_HANDLE, sizeof(Opal_TextureView) * num_images);

	VkSemaphoreCreateInfo semaphore_info = {0};
	semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

	VkBool32 success = VK_TRUE;
	for (uint32_t i = 0; i < num_images; ++i)
	{
		vulkan_result = device_ptr->vk.vkCreateSemaphore(vulkan_device, &semaphore_info, NULL, &vulkan_acquire_semaphores[i]);
		if (vulkan_result != VK_SUCCESS)
		{
			success = VK_FALSE;
			break;
		}

		vulkan_result = device_ptr->vk.vkCreateSemaphore(vulkan_device, &semaphore_info, NULL, &vulkan_present_semaphores[i]);
		if (vulkan_result != VK_SUCCESS)
		{
			success = VK_FALSE;
			break;
		}

		VkImageView vulkan_image_view = VK_NULL_HANDLE;

		VkImageViewCreateInfo image_view_info = {0};
		image_view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		image_view_info.image = vulkan_images[i];
		image_view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
		image_view_info.format = wanted_format;
		image_view_info.components.r = VK_COMPONENT_SWIZZLE_R;
		image_view_info.components.g = VK_COMPONENT_SWIZZLE_G;
		image_view_info.components.b = VK_COMPONENT_SWIZZLE_B;
		image_view_info.components.a = VK_COMPONENT_SWIZZLE_A;
		image_view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		image_view_info.subresourceRange.baseArrayLayer = 0;
		image_view_info.subresourceRange.layerCount = 1;
		image_view_info.subresourceRange.baseMipLevel = 0;
		image_view_info.subresourceRange.levelCount = 1;

		vulkan_result = device_ptr->vk.vkCreateImageView(vulkan_device, &image_view_info, NULL, &vulkan_image_view);
		if (vulkan_result != VK_SUCCESS)
		{
			success = VK_FALSE;
			break;
		}

		Vulkan_ImageView result = {0};
		result.image_view = vulkan_image_view;
		result.width = extent.width;
		result.height = extent.height;
		result.layer_count = 1;
		result.aspect_mask = VK_IMAGE_ASPECT_COLOR_BIT;
		result.format = desc->format.texture_format;
		result.swapchain_image = VK_TRUE;

		texture_views[i] = (Opal_TextureView)opal_poolAddElement(&device_ptr->image_views, &result);

		Vulkan_Image texture_result = {0};
		texture_result.image = vulkan_images[i];
		texture_result.width = extent.width;
		texture_result.height = extent.height;
		texture_result.depth = 1;
		texture_result.mip_count = 1;
		texture_result.layer_count = 1;
		texture_result.type = VK_IMAGE_TYPE_2D;
		texture_result.aspect_mask = VK_IMAGE_ASPECT_COLOR_BIT;
		texture_result.usage = desc->usage;
		texture_result.format = desc->format.texture_format;
		texture_result.swapchain_image = VK_TRUE;

		textures[i] = (Opal_Texture)opal_poolAddElement(&device_ptr->images, &texture_result);
	}

	if (success != VK_TRUE)
	{
		for (uint32_t i = 0; i < num_images; ++i)
		{
			device_ptr->vk.vkDestroySemaphore(vulkan_device, vulkan_acquire_semaphores[i], NULL);
			device_ptr->vk.vkDestroySemaphore(vulkan_device, vulkan_present_semaphores[i], NULL);

			if (texture_views[i] != OPAL_NULL_HANDLE)
			{
				Vulkan_ImageView *image_view_ptr = (Vulkan_ImageView *)opal_poolGetElement(&device_ptr->image_views, (Opal_PoolHandle)texture_views[i]);
				assert(image_view_ptr);

				device_ptr->vk.vkDestroyImageView(vulkan_device, image_view_ptr->image_view, NULL);
				opal_poolRemoveElement(&device_ptr->image_views, (Opal_PoolHandle)texture_views[i]);
			}

			if (textures[i] != OPAL_NULL_HANDLE)
				opal_poolRemoveElement(&device_ptr->images, (Opal_PoolHandle)textures[i]);
		}

		free(vulkan_acquire_semaphores);
		free(vulkan_present_semaphores);
		free(textures);
		free(texture_views);

		device_ptr->vk.vkDestroySwapchainKHR(vulkan_device, vulkan_swapchain, NULL);
		return OPAL_VULKAN_ERROR;
	}

	Vulkan_Swapchain result = {0};
	result.swapchain = vulkan_swapchain;
	result.present_queue = desc->queue;
	result.textures = textures;
	result.texture_views = texture_views;
	result.acquire_semaphores = vulkan_acquire_semaphores;
	result.present_semaphores = vulkan_present_semaphores;
	result.num_images = num_images;
	result.current_image = 0;
	result.current_semaphore = 0;

	*swapchain_ptr = result;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceAllocateMemory(Vulkan_Device *device_ptr, const Vulkan_AllocationDesc *desc, Vulkan_Allocation *allocation)
{
	assert(device_ptr);

	Vulkan_Allocator *allocator = &device_ptr->allocator;
	VkPhysicalDevice vulkan_physical_device = device_ptr->physical_device;

	// resolve allocation type (suballocated or dedicated)
	VkBool32 dedicated = (desc->hint == OPAL_ALLOCATION_HINT_PREFER_DEDICATED);
	const float heap_threshold = 0.7f;

	switch (desc->hint)
	{
		case OPAL_ALLOCATION_HINT_AUTO:
		{
			VkBool32 too_big_for_heap = desc->size > allocator->heap_size * heap_threshold;
			dedicated = too_big_for_heap || desc->requires_dedicated || desc->prefers_dedicated;
		}
		break;

		case OPAL_ALLOCATION_HINT_PREFER_HEAP:
		{
			VkBool32 wont_fit_in_heap = desc->size > allocator->heap_size;
			dedicated = wont_fit_in_heap || desc->requires_dedicated;
			break;
		}
	}

	// fetch memory properties
	VkPhysicalDeviceMemoryProperties memory_properties = {0};
	vkGetPhysicalDeviceMemoryProperties(vulkan_physical_device, &memory_properties);

	// loop over best memory types
	uint32_t memory_type_bits = desc->memory_type_bits;
	uint32_t memory_type = 0;

	while (memory_type_bits > 0)
	{
		Opal_Result opal_result = vulkan_helperFindBestMemoryType(&memory_properties, memory_type_bits, desc->required_flags, desc->preferred_flags, desc->not_preferred_flags, &memory_type);
		if (opal_result != OPAL_SUCCESS)
			return OPAL_NO_MEMORY;

		opal_result = OPAL_NO_MEMORY;

		if (dedicated == VK_FALSE)
			opal_result = vulkan_allocatorAllocateMemory(device_ptr, desc, memory_type, 0, allocation);

		if (opal_result == OPAL_NO_MEMORY)
			opal_result = vulkan_allocatorAllocateMemory(device_ptr, desc, memory_type, 1, allocation);

		if (opal_result == OPAL_SUCCESS)
			return OPAL_SUCCESS;

		memory_type_bits &= ~(1 << memory_type);
	}

	return OPAL_NO_MEMORY;
}

static Opal_Result vulkan_createBuffer(Vulkan_Device *device_ptr, const VkBufferCreateInfo *buffer_info, Opal_AllocationMemoryType memory_type, Opal_AllocationHint hint, VkBuffer *vulkan_buffer, Vulkan_Allocation *allocation)
{
	assert(device_ptr);
	assert(buffer_info);
	assert(vulkan_buffer);
	assert(allocation);

	VkDevice vulkan_device = device_ptr->device;

	// create buffer
	VkResult result = device_ptr->vk.vkCreateBuffer(vulkan_device, buffer_info, NULL, vulkan_buffer);
	if (result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	// get memory requirements
	VkMemoryRequirements2 memory_requirements = {0};
	VkMemoryDedicatedRequirements dedicated_requirements = {0};

	VkBufferMemoryRequirementsInfo2 memory_info = {0};
	memory_info.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;
	memory_info.buffer = *vulkan_buffer;

	dedicated_requirements.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;

	memory_requirements.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
	memory_requirements.pNext = &dedicated_requirements;
	device_ptr->vk.vkGetBufferMemoryRequirements2(vulkan_device, &memory_info, &memory_requirements);

	// fill allocation info
	Vulkan_AllocationDesc allocation_desc = {0};
	allocation_desc.size = memory_requirements.memoryRequirements.size;
	allocation_desc.alignment = memory_requirements.memoryRequirements.alignment;
	allocation_desc.memory_type_bits = memory_requirements.memoryRequirements.memoryTypeBits;
	allocation_desc.required_flags = vulkan_memory_required_flags[memory_type];
	allocation_desc.preferred_flags = vulkan_memory_preferred_flags[memory_type];
	allocation_desc.not_preferred_flags = vulkan_memory_not_preferred_flags[memory_type];
	allocation_desc.resource_type = VULKAN_RESOURCE_TYPE_LINEAR;
	allocation_desc.hint = hint;
	allocation_desc.prefers_dedicated = dedicated_requirements.prefersDedicatedAllocation;
	allocation_desc.requires_dedicated = dedicated_requirements.requiresDedicatedAllocation;

	Opal_Result opal_result = vulkan_deviceAllocateMemory(device_ptr, &allocation_desc, allocation);
	if (opal_result != OPAL_SUCCESS)
	{
		device_ptr->vk.vkDestroyBuffer(vulkan_device, *vulkan_buffer, NULL);
		return opal_result;
	}

	// bind memory
	result = device_ptr->vk.vkBindBufferMemory(vulkan_device, *vulkan_buffer, allocation->memory, allocation->offset);
	if (result != VK_SUCCESS)
	{
		device_ptr->vk.vkDestroyBuffer(vulkan_device, *vulkan_buffer, NULL);
		vulkan_allocatorFreeMemory(device_ptr, *allocation);
		return OPAL_VULKAN_ERROR;
	}

	return OPAL_SUCCESS;
}

static void vulkan_cmdPipelineBarrier(Vulkan_Device *device_ptr, Vulkan_CommandBuffer *command_buffer_ptr, const Opal_PassBarriersDesc *barriers)
{
	assert(device_ptr);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_NONE);
	assert(barriers);

	for (uint32_t i = 0; i < barriers->num_barriers; ++i)
	{
		const Opal_BarrierDesc *opal_barrier = &barriers->barriers[i];

		Vulkan_Fence *fence_ptr = NULL;
		if (opal_barrier->fence != OPAL_NULL_HANDLE)
		{
			fence_ptr = (Vulkan_Fence *)opal_poolGetElement(&device_ptr->fences, (Opal_PoolHandle)opal_barrier->fence);
			assert(fence_ptr);
		}

		VkPipelineStageFlags wait_stages = 0;
		VkPipelineStageFlags block_stages = 0;

		if (opal_barrier->wait_stages != OPAL_BARRIER_STAGE_NONE)
			wait_stages = vulkan_helperToPipelineWaitStages(opal_barrier->wait_stages);

		if (opal_barrier->block_stages != OPAL_BARRIER_STAGE_NONE)
			block_stages = vulkan_helperToPipelineBlockStages(opal_barrier->block_stages);

		for (uint32_t j = 0; j < opal_barrier->num_texture_transitions; ++j)
		{
			const Opal_TextureTransitionDesc *opal_transition = &opal_barrier->texture_transitions[j];

			Vulkan_Image *image_ptr = (Vulkan_Image *)opal_poolGetElement(&device_ptr->images, (Opal_PoolHandle)opal_transition->texture);
			assert(image_ptr);

			wait_stages |= vulkan_helperToImageWaitStages(opal_transition->state_before, image_ptr->format, image_ptr->swapchain_image);
			block_stages |= vulkan_helperToImageBlockStages(opal_transition->state_after, image_ptr->format);
		}

		wait_stages &= device_ptr->supported_pipeline_stages;
		block_stages &= device_ptr->supported_pipeline_stages;

		if (wait_stages == 0)
			wait_stages = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;

		if (block_stages == 0)
			block_stages = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;

		opal_bumpReset(&device_ptr->bump);
		uint32_t buffer_barriers_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkBufferMemoryBarrier) * opal_barrier->num_buffer_transitions);
		uint32_t texture_barriers_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkImageMemoryBarrier) * opal_barrier->num_texture_transitions);

		VkBufferMemoryBarrier *buffer_barriers = NULL;
		VkImageMemoryBarrier *texture_barriers = NULL;

		if (opal_barrier->num_buffer_transitions > 0)
		{
			buffer_barriers = (VkBufferMemoryBarrier *)(device_ptr->bump.data + buffer_barriers_offset);
			memset(buffer_barriers, 0, sizeof(VkBufferMemoryBarrier) * opal_barrier->num_buffer_transitions);

			for (uint32_t j = 0; j < opal_barrier->num_buffer_transitions; ++j)
			{
				const Opal_BufferTransitionDesc *opal_transition = &opal_barrier->buffer_transitions[j];
				VkBufferMemoryBarrier *vulkan_barrier = &buffer_barriers[j];

				Vulkan_Buffer *buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)opal_transition->buffer);
				assert(buffer_ptr);

				vulkan_barrier->sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;

				vulkan_barrier->srcAccessMask = vulkan_helperToBufferWaitAccessMask(buffer_ptr->usage, opal_transition->state_before, wait_stages);
				vulkan_barrier->dstAccessMask = vulkan_helperToBufferBlockAccessMask(buffer_ptr->usage, opal_transition->state_after, block_stages);

				vulkan_barrier->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				vulkan_barrier->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				vulkan_barrier->buffer = buffer_ptr->buffer;
				vulkan_barrier->size = VK_WHOLE_SIZE;
			}
		}

		if (opal_barrier->num_texture_transitions > 0)
		{
			texture_barriers = (VkImageMemoryBarrier *)(device_ptr->bump.data + texture_barriers_offset);
			memset(texture_barriers, 0, sizeof(VkImageMemoryBarrier) * opal_barrier->num_texture_transitions);

			for (uint32_t j = 0; j < opal_barrier->num_texture_transitions; ++j)
			{
				const Opal_TextureTransitionDesc *opal_transition = &opal_barrier->texture_transitions[j];
				VkImageMemoryBarrier *vulkan_barrier = &texture_barriers[j];

				Vulkan_Image *image_ptr = (Vulkan_Image *)opal_poolGetElement(&device_ptr->images, (Opal_PoolHandle)opal_transition->texture);
				assert(image_ptr);
				assert(opal_transition->mip_count > 0);
				assert(opal_transition->layer_count > 0);
				assert(opal_transition->base_mip + opal_transition->mip_count <= image_ptr->mip_count);
				assert(opal_transition->base_layer + opal_transition->layer_count <= image_ptr->layer_count);

				vulkan_barrier->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;

				vulkan_barrier->srcAccessMask = vulkan_helperToImageWaitAccessMask(image_ptr->usage, opal_transition->state_before, image_ptr->format, wait_stages);
				vulkan_barrier->dstAccessMask = vulkan_helperToImageBlockAccessMask(image_ptr->usage, opal_transition->state_after, image_ptr->format, block_stages);

				vulkan_barrier->oldLayout = vulkan_helperToImageLayout(image_ptr->usage, opal_transition->state_before, image_ptr->format);
				vulkan_barrier->newLayout = vulkan_helperToImageLayout(image_ptr->usage, opal_transition->state_after, image_ptr->format);
				vulkan_barrier->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				vulkan_barrier->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				vulkan_barrier->image = image_ptr->image;
				vulkan_barrier->subresourceRange.aspectMask = image_ptr->aspect_mask;
				vulkan_barrier->subresourceRange.baseMipLevel = opal_transition->base_mip;
				vulkan_barrier->subresourceRange.levelCount = opal_transition->mip_count;
				vulkan_barrier->subresourceRange.baseArrayLayer = opal_transition->base_layer;
				vulkan_barrier->subresourceRange.layerCount = opal_transition->layer_count;
			}
		}

		if (fence_ptr != NULL)
		{
			switch (opal_barrier->fence_op)
			{
				case OPAL_FENCE_OP_BEGIN:
				{
					device_ptr->vk.vkCmdSetEvent(command_buffer_ptr->command_buffer, fence_ptr->event, wait_stages);
				}
				break;

				case OPAL_FENCE_OP_END:
				{
					device_ptr->vk.vkCmdWaitEvents(
						command_buffer_ptr->command_buffer,
						1, &fence_ptr->event,
						wait_stages, block_stages,
						0, NULL,
						opal_barrier->num_buffer_transitions, buffer_barriers,
						opal_barrier->num_texture_transitions, texture_barriers
					);
				}
				break;

			}
		}
		else
		{
			device_ptr->vk.vkCmdPipelineBarrier(
				command_buffer_ptr->command_buffer,
				wait_stages, block_stages, 0,
				0, NULL,
				opal_barrier->num_buffer_transitions, buffer_barriers,
				opal_barrier->num_texture_transitions, texture_barriers
			);
		}
	}
}

static void vulkan_cmdStageBarrier(Vulkan_Device *device_ptr, Vulkan_CommandBuffer *command_buffer_ptr, const Opal_MemoryBarrierDesc *barriers, VkPipelineStageFlagBits stage)
{
	assert(device_ptr);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass != VULKAN_PASS_TYPE_NONE);
	assert(barriers);

	VkPipelineStageFlagBits src_stages = stage;
	VkPipelineStageFlagBits dst_stages = stage;

	VkAccessFlags src_access = VK_ACCESS_SHADER_WRITE_BIT;
	VkAccessFlags dst_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

	opal_bumpReset(&device_ptr->bump);
	uint32_t buffer_barriers_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkBufferMemoryBarrier) * barriers->num_buffers);
	uint32_t texture_barriers_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkImageMemoryBarrier) * barriers->num_textures);

	VkBufferMemoryBarrier *buffer_barriers = NULL;
	VkImageMemoryBarrier *texture_barriers = NULL;

	if (barriers->num_buffers > 0)
	{
		buffer_barriers = (VkBufferMemoryBarrier *)(device_ptr->bump.data + buffer_barriers_offset);
		memset(buffer_barriers, 0, sizeof(VkBufferMemoryBarrier) * barriers->num_buffers);

		for (uint32_t i = 0; i < barriers->num_buffers; ++i)
		{
			VkBufferMemoryBarrier *vulkan_barrier = &buffer_barriers[i];

			Vulkan_Buffer *buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)barriers->buffers[i]);
			assert(buffer_ptr);

			vulkan_barrier->sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
			vulkan_barrier->srcAccessMask = src_access;
			vulkan_barrier->dstAccessMask = dst_access;
			vulkan_barrier->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			vulkan_barrier->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			vulkan_barrier->buffer = buffer_ptr->buffer;
			vulkan_barrier->size = VK_WHOLE_SIZE;
		}
	}

	if (barriers->num_textures > 0)
	{
		texture_barriers = (VkImageMemoryBarrier *)(device_ptr->bump.data + texture_barriers_offset);
		memset(texture_barriers, 0, sizeof(VkImageMemoryBarrier) * barriers->num_textures);

		for (uint32_t i = 0; i < barriers->num_textures; ++i)
		{
			VkImageMemoryBarrier *vulkan_barrier = &texture_barriers[i];

			Vulkan_Image *image_ptr = (Vulkan_Image *)opal_poolGetElement(&device_ptr->images, (Opal_PoolHandle)barriers->textures[i]);
			assert(image_ptr);

			vulkan_barrier->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			vulkan_barrier->srcAccessMask = src_access;
			vulkan_barrier->dstAccessMask = dst_access;
			vulkan_barrier->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			vulkan_barrier->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			vulkan_barrier->oldLayout = VK_IMAGE_LAYOUT_GENERAL;
			vulkan_barrier->newLayout = VK_IMAGE_LAYOUT_GENERAL;
			vulkan_barrier->image = image_ptr->image;
			vulkan_barrier->subresourceRange.aspectMask = image_ptr->aspect_mask;
			vulkan_barrier->subresourceRange.baseMipLevel = 0;
			vulkan_barrier->subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
			vulkan_barrier->subresourceRange.baseArrayLayer = 0;
			vulkan_barrier->subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
		}
	}

	device_ptr->vk.vkCmdPipelineBarrier(
		command_buffer_ptr->command_buffer,
		src_stages, dst_stages, 0,
		0, NULL,
		barriers->num_buffers, buffer_barriers,
		barriers->num_textures, texture_barriers
	);
}

static void vulkan_cmdSetDescriptorSet(Vulkan_Device *device_ptr, Vulkan_CommandBuffer *command_buffer_ptr, VkPipelineBindPoint vulkan_bind_point, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	assert(device_ptr);
	assert(command_buffer_ptr);
	assert(descriptor_set);

	Vulkan_PipelineLayout *pipeline_layout_ptr = (Vulkan_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)command_buffer_ptr->pipeline_layout);
	assert(pipeline_layout_ptr);
	assert(index != pipeline_layout_ptr->dynamic_set_index);

	Vulkan_DescriptorSet *descriptor_set_ptr = (Vulkan_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	uint32_t buffer_index = 0;
	VkDeviceSize buffer_offset = descriptor_set_ptr->allocation.offset * device_ptr->descriptor_buffer_properties.descriptorBufferOffsetAlignment;

	device_ptr->vk.vkCmdSetDescriptorBufferOffsetsEXT(command_buffer_ptr->command_buffer, vulkan_bind_point, pipeline_layout_ptr->layout, index, 1, &buffer_index, &buffer_offset);
}

static void vulkan_cmdSetDynamicDescriptorSet(Vulkan_Device *device_ptr, Vulkan_CommandBuffer *command_buffer_ptr, VkPipelineBindPoint vulkan_bind_point, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	assert(device_ptr);
	assert(command_buffer_ptr);
	assert(descriptor_set);
	assert(num_dynamic_offsets == 0 || dynamic_offsets);

	Vulkan_PipelineLayout *pipeline_layout_ptr = (Vulkan_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)command_buffer_ptr->pipeline_layout);
	assert(pipeline_layout_ptr);
	assert(pipeline_layout_ptr->dynamic_set_index != UINT32_MAX);

	Vulkan_DescriptorSet *descriptor_set_ptr = (Vulkan_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);
	assert(descriptor_set_ptr->dynamic_entries);

	Vulkan_DescriptorSetLayout *descriptor_set_layout_ptr = (Vulkan_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)descriptor_set_ptr->layout);
	assert(descriptor_set_layout_ptr);
	assert((descriptor_set_layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0);

	uint32_t num_entries = descriptor_set_layout_ptr->num_entries;
	assert(num_dynamic_offsets == num_entries);
	OPAL_UNUSED(num_dynamic_offsets);

	opal_bumpReset(&device_ptr->bump);
	uint32_t writes_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkWriteDescriptorSet) * num_entries);
	uint32_t buffers_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkDescriptorBufferInfo) * num_entries);

	VkWriteDescriptorSet *writes = (VkWriteDescriptorSet *)(device_ptr->bump.data + writes_offset);
	VkDescriptorBufferInfo *buffers = (VkDescriptorBufferInfo *)(device_ptr->bump.data + buffers_offset);

	memset(writes, 0, sizeof(VkWriteDescriptorSet) * num_entries);
	memset(buffers, 0, sizeof(VkDescriptorBufferInfo) * num_entries);

	for (uint32_t i = 0; i < num_entries; ++i)
	{
		const VkDescriptorSetLayoutBinding *info = &descriptor_set_layout_ptr->entries[i];
		const Opal_DescriptorSetEntry *entry = &descriptor_set_ptr->dynamic_entries[i];

		VkWriteDescriptorSet *write = &writes[i];
		write->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write->dstBinding = info->binding;
		write->descriptorCount = 1;
		write->descriptorType = info->descriptorType;
		write->pBufferInfo = &buffers[i];

		if (info->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
		{
			Opal_BufferView buffer_view = entry->data.buffer_view;
			Vulkan_Buffer *buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer_view.buffer);
			assert(buffer_ptr);

			buffers[i].buffer = buffer_ptr->buffer;
			buffers[i].offset = buffer_view.offset + dynamic_offsets[i];
			buffers[i].range = buffer_view.size;
		}
		else if (info->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
		{
			Opal_StorageBufferView buffer_view = entry->data.storage_buffer_view;
			Vulkan_Buffer *buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer_view.buffer);
			assert(buffer_ptr);

			buffers[i].buffer = buffer_ptr->buffer;
			buffers[i].offset = buffer_view.offset + dynamic_offsets[i];
			buffers[i].range = buffer_view.element_size * buffer_view.num_elements;
		}
		else
		{
			assert(0);
		}
	}

	device_ptr->vk.vkCmdPushDescriptorSetKHR(command_buffer_ptr->command_buffer, vulkan_bind_point, pipeline_layout_ptr->layout, pipeline_layout_ptr->dynamic_set_index, num_entries, writes);
}

/*
 */
static void vulkan_destroySemaphore(Vulkan_Device *device_ptr, Vulkan_Semaphore *semaphore_ptr)
{
	assert(device_ptr);
	assert(semaphore_ptr);

	device_ptr->vk.vkDestroySemaphore(device_ptr->device, semaphore_ptr->semaphore, NULL);
}

static void vulkan_destroyFence(Vulkan_Device *device_ptr, Vulkan_Fence *fence_ptr)
{
	assert(device_ptr);
	assert(fence_ptr);

	device_ptr->vk.vkDestroyEvent(device_ptr->device, fence_ptr->event, NULL);
}

static void vulkan_destroyBuffer(Vulkan_Device *device_ptr, Vulkan_Buffer *buffer_ptr)
{
	assert(device_ptr);
	assert(buffer_ptr);

#if OPAL_HAS_VMA
	if (device_ptr->use_vma)
	{
		if (buffer_ptr->map_count > 0)
			vmaUnmapMemory(device_ptr->vma_allocator, buffer_ptr->vma_allocation);

		vmaDestroyBuffer(device_ptr->vma_allocator, buffer_ptr->buffer, buffer_ptr->vma_allocation);
	}
	else
#endif
	{
		if (buffer_ptr->map_count > 0)
			vulkan_allocatorUnmapMemory(device_ptr, buffer_ptr->allocation);
		
		device_ptr->vk.vkDestroyBuffer(device_ptr->device, buffer_ptr->buffer, NULL);
		vulkan_allocatorFreeMemory(device_ptr, buffer_ptr->allocation);
	}
}

static void vulkan_destroyTexture(Vulkan_Device *device_ptr, Vulkan_Image *image_ptr)
{
	assert(device_ptr);
	assert(image_ptr);

#if OPAL_HAS_VMA
	if (device_ptr->use_vma)
	{
		vmaDestroyImage(device_ptr->vma_allocator, image_ptr->image, image_ptr->vma_allocation);
	}
	else
#endif
	{
		device_ptr->vk.vkDestroyImage(device_ptr->device, image_ptr->image, NULL);
		vulkan_allocatorFreeMemory(device_ptr, image_ptr->allocation);
	}
}

static void vulkan_destroyTextureView(Vulkan_Device *device_ptr, Vulkan_ImageView *image_view_ptr)
{
	assert(device_ptr);
	assert(image_view_ptr);

	device_ptr->vk.vkDestroyImageView(device_ptr->device, image_view_ptr->image_view, NULL);
}

static void vulkan_destroySampler(Vulkan_Device *device_ptr, Vulkan_Sampler *sampler_ptr)
{
	assert(device_ptr);
	assert(sampler_ptr);

	device_ptr->vk.vkDestroySampler(device_ptr->device, sampler_ptr->sampler, NULL);
}

static void vulkan_destroyAccelerationStructure(Vulkan_Device *device_ptr, Vulkan_AccelerationStructure *acceleration_structure_ptr)
{
	assert(device_ptr);
	assert(acceleration_structure_ptr);

	device_ptr->vk.vkDestroyAccelerationStructureKHR(device_ptr->device, acceleration_structure_ptr->acceleration_structure, NULL);

#if OPAL_HAS_VMA
	if (device_ptr->use_vma)
	{
		vmaDestroyBuffer(device_ptr->vma_allocator, acceleration_structure_ptr->buffer, acceleration_structure_ptr->vma_allocation);
	}
	else
#endif
	{
		device_ptr->vk.vkDestroyBuffer(device_ptr->device, acceleration_structure_ptr->buffer, NULL);
		vulkan_allocatorFreeMemory(device_ptr, acceleration_structure_ptr->allocation);
	}
}

static void vulkan_destroyShaderBindingTable(Vulkan_Device *device_ptr, Vulkan_ShaderBindingTable *shader_binding_table_ptr)
{
	assert(device_ptr);
	assert(shader_binding_table_ptr);

	if (shader_binding_table_ptr->buffer != VK_NULL_HANDLE)
	{
#if OPAL_HAS_VMA
		if (device_ptr->use_vma)
		{
			vmaUnmapMemory(device_ptr->vma_allocator, shader_binding_table_ptr->vma_allocation);
			vmaDestroyBuffer(device_ptr->vma_allocator, shader_binding_table_ptr->buffer, shader_binding_table_ptr->vma_allocation);
		}
		else
#endif
		{
			device_ptr->vk.vkDestroyBuffer(device_ptr->device, shader_binding_table_ptr->buffer, NULL);
			vulkan_allocatorUnmapMemory(device_ptr, shader_binding_table_ptr->allocation);
			vulkan_allocatorFreeMemory(device_ptr, shader_binding_table_ptr->allocation);
		}
	}
}

static void vulkan_destroyCommandAllocator(Vulkan_Device *device_ptr, Vulkan_CommandAllocator *command_allocator_ptr)
{
	assert(device_ptr);
	assert(command_allocator_ptr);

	device_ptr->vk.vkDestroyCommandPool(device_ptr->device, command_allocator_ptr->pool, NULL);
}

static void vulkan_destroyShader(Vulkan_Device *device_ptr, Vulkan_Shader *shader_ptr)
{
	assert(device_ptr);
	assert(shader_ptr);

	device_ptr->vk.vkDestroyShaderModule(device_ptr->device, shader_ptr->shader, NULL);
}

static void vulkan_destroyDescriptorSet(Vulkan_Device *device_ptr, Vulkan_DescriptorSet *descriptor_set_ptr)
{
	assert(device_ptr);
	assert(descriptor_set_ptr);

	free(descriptor_set_ptr->dynamic_entries);
	descriptor_set_ptr->dynamic_entries = NULL;

	if (descriptor_set_ptr->allocation.metadata != OPAL_NODE_INDEX_NULL)
	{
		Vulkan_DescriptorHeap *descriptor_heap_ptr = (Vulkan_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)descriptor_set_ptr->heap);
		assert(descriptor_heap_ptr);

		Opal_Result opal_result = opal_heapFree(&descriptor_heap_ptr->heap, descriptor_set_ptr->allocation);
		assert(opal_result == OPAL_SUCCESS);
	}
}

static void vulkan_destroyDescriptorSetLayout(Vulkan_Device *device_ptr, Vulkan_DescriptorSetLayout *descriptor_set_layout_ptr)
{
	assert(device_ptr);
	assert(descriptor_set_layout_ptr);

	device_ptr->vk.vkDestroyDescriptorSetLayout(device_ptr->device, descriptor_set_layout_ptr->layout, NULL);
	free(descriptor_set_layout_ptr->entries);
	free(descriptor_set_layout_ptr->offsets);
}

static void vulkan_destroyDescriptorHeap(Vulkan_Device *device_ptr, Vulkan_DescriptorHeap *descriptor_heap_ptr)
{
	assert(device_ptr);
	assert(descriptor_heap_ptr);

	opal_heapShutdown(&descriptor_heap_ptr->heap);

#if OPAL_HAS_VMA
	if (device_ptr->use_vma)
	{
		vmaDestroyBuffer(device_ptr->vma_allocator, descriptor_heap_ptr->buffer, descriptor_heap_ptr->vma_allocation);
		return;
	}
#endif

	device_ptr->vk.vkDestroyBuffer(device_ptr->device, descriptor_heap_ptr->buffer, NULL);
	vulkan_allocatorUnmapMemory(device_ptr, descriptor_heap_ptr->allocation);
	vulkan_allocatorFreeMemory(device_ptr, descriptor_heap_ptr->allocation);
}

static void vulkan_destroyPipelineLayout(Vulkan_Device *device_ptr, Vulkan_PipelineLayout *pipeline_layout_ptr)
{
	assert(device_ptr);
	assert(pipeline_layout_ptr);

	device_ptr->vk.vkDestroyPipelineLayout(device_ptr->device, pipeline_layout_ptr->layout, NULL);
}

static void vulkan_destroyGraphicsPipeline(Vulkan_Device *device_ptr, Vulkan_GraphicsPipeline *pipeline_ptr)
{
	assert(device_ptr);
	assert(pipeline_ptr);

	device_ptr->vk.vkDestroyPipeline(device_ptr->device, pipeline_ptr->pipeline, NULL);
}

static void vulkan_destroyComputePipeline(Vulkan_Device *device_ptr, Vulkan_ComputePipeline *pipeline_ptr)
{
	assert(device_ptr);
	assert(pipeline_ptr);

	device_ptr->vk.vkDestroyPipeline(device_ptr->device, pipeline_ptr->pipeline, NULL);
}

static void vulkan_destroyRaytracePipeline(Vulkan_Device *device_ptr, Vulkan_RaytracePipeline *pipeline_ptr)
{
	assert(device_ptr);
	assert(pipeline_ptr);

	device_ptr->vk.vkDestroyPipeline(device_ptr->device, pipeline_ptr->pipeline, NULL);
	free(pipeline_ptr->shader_handles);
}

static void vulkan_destroySwapchain(Vulkan_Device *device_ptr, Vulkan_Swapchain *swapchain_ptr)
{
	assert(device_ptr);
	assert(swapchain_ptr);

	for (uint32_t i = 0; i < swapchain_ptr->num_images; ++i)
	{
		device_ptr->vk.vkDestroySemaphore(device_ptr->device, swapchain_ptr->acquire_semaphores[i], NULL);
		device_ptr->vk.vkDestroySemaphore(device_ptr->device, swapchain_ptr->present_semaphores[i], NULL);

		Vulkan_ImageView *image_view_ptr = (Vulkan_ImageView *)opal_poolGetElement(&device_ptr->image_views, (Opal_PoolHandle)swapchain_ptr->texture_views[i]);
		assert(image_view_ptr);

		vulkan_destroyTextureView(device_ptr, image_view_ptr);
		opal_poolRemoveElement(&device_ptr->image_views, (Opal_PoolHandle)swapchain_ptr->texture_views[i]);
		opal_poolRemoveElement(&device_ptr->images, (Opal_PoolHandle)swapchain_ptr->textures[i]);
	}

	free(swapchain_ptr->acquire_semaphores);
	free(swapchain_ptr->present_semaphores);
	free(swapchain_ptr->textures);
	free(swapchain_ptr->texture_views);

	device_ptr->vk.vkDestroySwapchainKHR(device_ptr->device, swapchain_ptr->swapchain, NULL);
}

/*
 */
static Opal_Result vulkan_deviceGetInfo(Opal_Device this, Opal_DeviceInfo *info)
{
	assert(this);
	assert(info);

	Vulkan_Device *ptr = (Vulkan_Device *)this;
	return vulkan_helperFillDeviceInfo(ptr->physical_device, info);
}

static Opal_Result vulkan_deviceGetQueue(Opal_Device this, Opal_DeviceEngineType engine_type, uint32_t index, Opal_Queue *queue)
{
	assert(this);
	assert(queue);
	assert(engine_type < OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX);

	Vulkan_Device *ptr = (Vulkan_Device *)this;
	uint32_t queue_count = ptr->device_engines_info.queue_counts[engine_type];

	if (index >= queue_count)
		return OPAL_INVALID_QUEUE_INDEX;

	Opal_Queue *queue_handles = ptr->queue_handles[engine_type];
	assert(queue_handles);

	*queue = queue_handles[index];
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceGetAccelerationStructurePrebuildInfo(Opal_Device this, const Opal_AccelerationStructureBuildDesc *desc, Opal_AccelerationStructurePrebuildInfo *info)
{
	assert(this);
	assert(desc);
	assert(info);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	VkDevice vulkan_device = device_ptr->device;

	uint32_t num_entries = 1;
	if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL)
		num_entries = desc->input.bottom_level.num_geometries;

	opal_bumpReset(&device_ptr->bump);
	uint32_t entries_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkAccelerationStructureGeometryKHR) * num_entries);
	uint32_t max_primive_counts_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(uint32_t) * num_entries);

	VkAccelerationStructureGeometryKHR *entries = (VkAccelerationStructureGeometryKHR *)(device_ptr->bump.data + entries_offset);
	memset(entries, 0, sizeof(VkAccelerationStructureGeometryKHR) * num_entries);

	uint32_t *max_primitive_counts = (uint32_t *)(device_ptr->bump.data + max_primive_counts_offset);
	memset(max_primitive_counts, 0, sizeof(uint32_t) * num_entries);

	if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL)
	{
		for (uint32_t i = 0; i < num_entries; ++i)
		{
			const Opal_AccelerationStructureGeometry *opal_geometry = &desc->input.bottom_level.geometries[i];
			VkAccelerationStructureGeometryKHR *geometry = &entries[i];
			
			geometry->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
			geometry->geometryType = vulkan_helperToAccelerationStructureGeometryType(opal_geometry->type);
			geometry->flags = vulkan_helperToAccelerationStructureGeometryFlags(opal_geometry->flags);

			if (opal_geometry->type == OPAL_ACCELERATION_STRUCTURE_GEOMETRY_TYPE_TRIANGLES)
			{
				const Opal_AccelerationStructureGeometryDataTriangles *opal_triangles = &opal_geometry->data.triangles;
				VkAccelerationStructureGeometryTrianglesDataKHR *triangles = &geometry->geometry.triangles;

				triangles->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
				triangles->vertexFormat = vulkan_helperToVertexFormat(opal_triangles->vertex_format);
				triangles->vertexStride = opal_triangles->vertex_stride;
				triangles->maxVertex = opal_triangles->num_vertices - 1;
				triangles->indexType = vulkan_helperToIndexType(opal_triangles->index_format);

				max_primitive_counts[i] = opal_triangles->num_vertices / 3;

				if (opal_triangles->index_buffer.buffer != OPAL_NULL_HANDLE)
					max_primitive_counts[i] = opal_triangles->num_indices / 3;
			}
			else if (opal_geometry->type == OPAL_ACCELERATION_STRUCTURE_GEOMETRY_TYPE_AABBS)
			{
				const Opal_AccelerationStructureGeometryDataAABBs *opal_aabbs = &opal_geometry->data.aabbs;
				VkAccelerationStructureGeometryAabbsDataKHR *aabbs = &geometry->geometry.aabbs;

				aabbs->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
				aabbs->stride = opal_aabbs->stride;

				max_primitive_counts[i] = opal_aabbs->num_entries;
			}
			else
				assert(0);
		}
	}
	else if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL)
	{
		VkAccelerationStructureGeometryKHR *geometry = &entries[0];
		const Opal_AccelerationStructureBuildInputTopLevel *input = &desc->input.top_level;

		geometry->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
		geometry->geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;

		VkAccelerationStructureGeometryInstancesDataKHR *instances = &geometry->geometry.instances;
		instances->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
		instances->arrayOfPointers = VK_FALSE;

		max_primitive_counts[0] = input->num_instances;
		num_entries = 1;
	}
	else
		assert(0);

	VkAccelerationStructureBuildGeometryInfoKHR build_info = {0};
	build_info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	build_info.type = vulkan_helperToAccelerationStructureType(desc->type);
	build_info.flags = vulkan_helperToAccelerationStructureBuildFlags(desc->build_flags);
	build_info.mode = vulkan_helperToAccelerationStructureBuildMode(desc->build_mode);
	build_info.geometryCount = num_entries;
	build_info.pGeometries = entries;

	VkAccelerationStructureBuildSizesInfoKHR size_info = {0};
	size_info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;

	device_ptr->vk.vkGetAccelerationStructureBuildSizesKHR(vulkan_device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &build_info, max_primitive_counts, &size_info);

	info->acceleration_structure_size = size_info.accelerationStructureSize;
	info->build_scratch_size = size_info.buildScratchSize;
	info->update_scratch_size = size_info.updateScratchSize;

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceGetBufferTextureLayout(Opal_Device this, Opal_TextureFormat format, uint32_t plane, Opal_Extent3D size, uint32_t layer_count, Opal_BufferTextureLayout *layout)
{
	assert(this);
	assert(layout);
	assert(size.width > 0);
	assert(size.height > 0);
	assert(size.depth > 0);
	assert(layer_count > 0);
	assert(size.depth == 1 || layer_count == 1);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Opal_FormatBlock block = opal_formatGetBlock(opal_formatToPlaneCopyFormat(format, plane));
	if (block.size == 0)
		return OPAL_TEXTURE_FORMAT_NOT_SUPPORTED;

	uint32_t row_alignment = max(block.size, (uint32_t)device_ptr->optimal_buffer_copy_row_pitch_alignment);
	uint32_t offset_alignment = max(max(block.size, 4), (uint32_t)device_ptr->optimal_buffer_copy_offset_alignment);

	uint32_t num_columns = (size.width + block.width - 1) / block.width;
	uint32_t num_rows = (size.height + block.height - 1) / block.height;

	layout->offset_alignment = offset_alignment;
	layout->row_size = alignUp(num_columns * block.size, row_alignment);
	layout->num_rows = num_rows;
	layout->slice_size = (uint64_t)layout->row_size * num_rows;
	layout->size = layout->slice_size * size.depth * layer_count;

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceGetSupportedSurfaceFormats(Opal_Device this, Opal_Surface surface, uint32_t *num_formats, Opal_SurfaceFormat *formats)
{
	assert(this);
	assert(surface);
	assert(num_formats);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_Instance *instance_ptr = device_ptr->instance;
	VkPhysicalDevice vulkan_physical_device = device_ptr->physical_device;

	// surface
	Vulkan_Surface *surface_ptr = (Vulkan_Surface *)opal_poolGetElement(&instance_ptr->surfaces, (Opal_PoolHandle)surface);
	assert(surface_ptr);

	VkSurfaceKHR vulkan_surface = surface_ptr->surface;

	uint32_t num_vulkan_formats = 0;
	vkGetPhysicalDeviceSurfaceFormatsKHR(vulkan_physical_device, vulkan_surface, &num_vulkan_formats, NULL);

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(VkSurfaceFormatKHR) * num_vulkan_formats);
	VkSurfaceFormatKHR *vulkan_formats = (VkSurfaceFormatKHR *)(device_ptr->bump.data);

	vkGetPhysicalDeviceSurfaceFormatsKHR(vulkan_physical_device, vulkan_surface, &num_vulkan_formats, vulkan_formats);

	static VkFormat allowed_formats[] =
	{
		VK_FORMAT_B8G8R8A8_UNORM,
		VK_FORMAT_B8G8R8A8_SRGB,
		VK_FORMAT_R8G8B8A8_UNORM,
		VK_FORMAT_R8G8B8A8_SRGB,
		VK_FORMAT_R16G16B16A16_SFLOAT,
		// TODO: add rgb10a2 support
	};
	static uint32_t num_allowed_formats = sizeof(allowed_formats) / sizeof(VkFormat);

	static VkColorSpaceKHR allowed_color_spaces[] =
	{
		VK_COLORSPACE_SRGB_NONLINEAR_KHR,
		// TODO: add more color spaces
		// TODO: add hdr10 color space
	};
	static uint32_t num_allowed_color_spaces = sizeof(allowed_color_spaces) / sizeof(VkColorSpaceKHR);

	uint32_t num_supported_formats = 0;
	for (uint32_t i = 0; i < num_vulkan_formats; ++i)
	{
		VkFormat format = vulkan_formats[i].format;
		VkColorSpaceKHR color_space = vulkan_formats[i].colorSpace;

		VkBool32 format_allowed = VK_FALSE;
		for (uint32_t j = 0; j < num_allowed_formats; ++j)
		{
			if (allowed_formats[j] != format)
				continue;

			format_allowed = VK_TRUE;
			break;
		}

		if (format_allowed == VK_FALSE)
			continue;

		VkBool32 color_space_allowed = VK_FALSE;
		for (uint32_t j = 0; j < num_allowed_color_spaces; ++j)
		{
			if (allowed_color_spaces[j] != color_space)
				continue;

			color_space_allowed = VK_TRUE;
			break;
		}
		
		if (color_space_allowed == VK_FALSE)
			continue;

		if (formats)
		{
			formats[num_supported_formats].texture_format = vulkan_helperFromImageFormat(format);
			formats[num_supported_formats].color_space = vulkan_helperFromColorSpace(color_space);
		}

		num_supported_formats++;
	}

	*num_formats = num_supported_formats;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceGetSupportedPresentModes(Opal_Device this, Opal_Surface surface, uint32_t *num_present_modes, Opal_PresentMode *present_modes)
{
	assert(this);
	assert(surface);
	assert(num_present_modes);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_Instance *instance_ptr = device_ptr->instance;
	VkPhysicalDevice vulkan_physical_device = device_ptr->physical_device;

	// surface
	Vulkan_Surface *surface_ptr = (Vulkan_Surface *)opal_poolGetElement(&instance_ptr->surfaces, (Opal_PoolHandle)surface);
	assert(surface_ptr);

	VkSurfaceKHR vulkan_surface = surface_ptr->surface;

	uint32_t num_vulkan_modes = 0;
	vkGetPhysicalDeviceSurfacePresentModesKHR(vulkan_physical_device, vulkan_surface, &num_vulkan_modes, NULL);

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(VkPresentModeKHR) * num_vulkan_modes);
	VkPresentModeKHR *vulkan_modes = (VkPresentModeKHR *)(device_ptr->bump.data);

	vkGetPhysicalDeviceSurfacePresentModesKHR(vulkan_physical_device, vulkan_surface, &num_vulkan_modes, vulkan_modes);

	static VkPresentModeKHR allowed_present_modes[] =
	{
		VK_PRESENT_MODE_IMMEDIATE_KHR,
		VK_PRESENT_MODE_MAILBOX_KHR,
		VK_PRESENT_MODE_FIFO_KHR,
	};
	static uint32_t num_allowed_present_modes = sizeof(allowed_present_modes) / sizeof(VkPresentModeKHR);

	uint32_t num_supported_modes = 0;
	for (uint32_t i = 0; i < num_vulkan_modes; ++i)
	{
		VkPresentModeKHR mode = vulkan_modes[i];

		VkBool32 mode_allowed = VK_FALSE;
		for (uint32_t j = 0; j < num_allowed_present_modes; ++j)
		{
			if (allowed_present_modes[j] != mode)
				continue;

			mode_allowed = VK_TRUE;
			break;
		}

		if (mode_allowed == VK_FALSE)
			continue;

		if (present_modes)
			present_modes[num_supported_modes] = vulkan_helperFromPresentMode(mode);

		num_supported_modes++;
	}

	*num_present_modes = num_supported_modes;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceGetPreferredSurfaceFormat(Opal_Device this, Opal_Surface surface, Opal_SurfaceFormat *format)
{
	assert(this);
	assert(surface);
	assert(format);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	uint32_t num_formats = 0;
	vulkan_deviceGetSupportedSurfaceFormats(this, surface, &num_formats, NULL);

	if (num_formats == 0)
		return OPAL_SURFACE_NOT_DRAWABLE;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(Opal_SurfaceFormat) * num_formats);
	Opal_SurfaceFormat *formats = (Opal_SurfaceFormat *)(device_ptr->bump.data);

	vulkan_deviceGetSupportedSurfaceFormats(this, surface, &num_formats, formats);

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

static Opal_Result vulkan_deviceGetPreferredSurfacePresentMode(Opal_Device this, Opal_Surface surface, Opal_PresentMode *present_mode)
{
	assert(this);
	assert(surface);
	assert(present_mode);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	uint32_t num_present_modes = 0;
	vulkan_deviceGetSupportedPresentModes(this, surface, &num_present_modes, NULL);

	if (num_present_modes == 0)
		return OPAL_SURFACE_NOT_PRESENTABLE;

	opal_bumpReset(&device_ptr->bump);
	opal_bumpAlloc(&device_ptr->bump, sizeof(Opal_PresentMode) * num_present_modes);
	Opal_PresentMode *present_modes = (Opal_PresentMode *)(device_ptr->bump.data);

	vulkan_deviceGetSupportedPresentModes(this, surface, &num_present_modes, present_modes);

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

static Opal_Result vulkan_deviceCreateSemaphore(Opal_Device this, const Opal_SemaphoreDesc *desc, Opal_Semaphore *semaphore)
{
	assert(this);
	assert(desc);
	assert(semaphore);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	VkSemaphore vulkan_semaphore = VK_NULL_HANDLE;

	VkSemaphoreTypeCreateInfoKHR semaphore_type_info = {0};
	semaphore_type_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO_KHR;
	semaphore_type_info.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE_KHR;
	semaphore_type_info.initialValue = desc->initial_value;

	VkSemaphoreCreateInfo semaphore_info = {0};
	semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	semaphore_info.pNext = &semaphore_type_info;

	VkResult vulkan_result = device_ptr->vk.vkCreateSemaphore(vulkan_device, &semaphore_info, NULL, &vulkan_semaphore);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	Vulkan_Semaphore result = {0};
	result.semaphore = vulkan_semaphore;

	*semaphore = (Opal_Semaphore)opal_poolAddElement(&device_ptr->semaphores, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateFence(Opal_Device this, Opal_Fence *fence)
{
	assert(this);
	assert(fence);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	VkEvent vulkan_event = VK_NULL_HANDLE;

	VkEventCreateInfo event_info = {0};
	event_info.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO;

	VkResult vulkan_result = device_ptr->vk.vkCreateEvent(vulkan_device, &event_info, NULL, &vulkan_event);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	Vulkan_Fence result = {0};
	result.event = vulkan_event;

	*fence = (Opal_Fence)opal_poolAddElement(&device_ptr->fences, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateBuffer(Opal_Device this, const Opal_BufferDesc *desc, Opal_Buffer *buffer)
{
	assert(this);
	assert(desc);
	assert(buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	VkBuffer vulkan_buffer = VK_NULL_HANDLE;

	VkBufferCreateInfo buffer_info = {0};
	buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	buffer_info.size = desc->size;
	buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	buffer_info.usage = vulkan_helperToBufferUsage(desc->usage);
	
	// TODO: ideally, we should check buffer_device_address feature availability and skip this if it's not present
	buffer_info.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT_KHR;

	Vulkan_Allocation allocation = {0};

#ifdef OPAL_HAS_VMA
	VmaAllocation vma_allocation = VK_NULL_HANDLE;

	if (device_ptr->use_vma > 0)
	{
		VmaAllocationCreateInfo allocation_info = {0};
		allocation_info.preferredFlags = vulkan_memory_preferred_flags[desc->memory_type];
		allocation_info.requiredFlags = vulkan_memory_required_flags[desc->memory_type];

		VkResult result = vmaCreateBuffer(device_ptr->vma_allocator, &buffer_info, &allocation_info, &vulkan_buffer, &vma_allocation, NULL);
		if (result != VK_SUCCESS)
			return OPAL_VULKAN_ERROR;
	}
	else
#endif
	{
		Opal_Result result = vulkan_createBuffer(device_ptr, &buffer_info, desc->memory_type, desc->hint, &vulkan_buffer, &allocation);
		if (result != OPAL_SUCCESS)
			return result;
	}

	// TODO: ideally, we should check buffer_device_address feature availability and skip this if it's not present
	VkBufferDeviceAddressInfoKHR buffer_address_info = {0};
	buffer_address_info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO_KHR;
	buffer_address_info.buffer = vulkan_buffer;

	VkDeviceAddress device_address = device_ptr->vk.vkGetBufferDeviceAddressKHR(vulkan_device, &buffer_address_info);

	// create opal struct
	Vulkan_Buffer result = {0};
	result.buffer = vulkan_buffer;
#if OPAL_HAS_VMA
	result.vma_allocation = vma_allocation;
#endif
	result.allocation = allocation;
	result.device_address = device_address;
	result.usage = desc->usage;

	*buffer = (Opal_Buffer)opal_poolAddElement(&device_ptr->buffers, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateTexture(Opal_Device this, const Opal_TextureDesc *desc, Opal_Texture *texture)
{
	assert(this);
	assert(desc);
	assert(texture);
	assert(desc->type != OPAL_TEXTURE_TYPE_3D || desc->layer_count == 1);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	VkImage vulkan_image = VK_NULL_HANDLE;

	VkImageCreateInfo image_info = {0};
	image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	image_info.flags = vulkan_helperToImageCreateFlags(desc);
	image_info.imageType = vulkan_helperToImageType(desc->type);
	image_info.format = vulkan_helperToImageFormat(desc->format);
	image_info.extent.width = desc->width;
	image_info.extent.height = desc->height;
	image_info.extent.depth = desc->depth;
	image_info.mipLevels = desc->mip_count;
	image_info.arrayLayers = desc->layer_count;
	image_info.samples = vulkan_helperToSamples(desc->samples);
	image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
	image_info.usage = vulkan_helperToImageUsage(desc->usage, desc->format);
	image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	Vulkan_Allocation allocation = {0};

#if OPAL_HAS_VMA
	VmaAllocation vma_allocation = VK_NULL_HANDLE;

	if (device_ptr->use_vma > 0)
	{
		VmaAllocationCreateInfo allocation_info = {0};
		allocation_info.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

		VkResult result = vmaCreateImage(device_ptr->vma_allocator, &image_info, &allocation_info, &vulkan_image, &vma_allocation, NULL);
		if (result != VK_SUCCESS)
			return OPAL_VULKAN_ERROR;
	}
	else
#endif
	{
		// create image
		VkResult result = device_ptr->vk.vkCreateImage(vulkan_device, &image_info, NULL, &vulkan_image);
		if (result != VK_SUCCESS)
			return OPAL_VULKAN_ERROR;

		// get memory requirements
		VkMemoryRequirements2 memory_requirements = {0};
		VkMemoryDedicatedRequirements dedicated_requirements = {0};

		VkImageMemoryRequirementsInfo2 memory_info = {0};
		memory_info.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2;
		memory_info.image = vulkan_image;

		dedicated_requirements.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;

		memory_requirements.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
		memory_requirements.pNext = &dedicated_requirements;
		device_ptr->vk.vkGetImageMemoryRequirements2(vulkan_device, &memory_info, &memory_requirements);

		// fill allocation info
		Vulkan_AllocationDesc allocation_desc = {0};
		allocation_desc.size = memory_requirements.memoryRequirements.size;
		allocation_desc.alignment = memory_requirements.memoryRequirements.alignment;
		allocation_desc.memory_type_bits = memory_requirements.memoryRequirements.memoryTypeBits;
		allocation_desc.required_flags = 0;
		allocation_desc.preferred_flags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
		allocation_desc.not_preferred_flags = 0;
		allocation_desc.resource_type = VULKAN_RESOURCE_TYPE_NONLINEAR;
		allocation_desc.hint = desc->hint;
		allocation_desc.prefers_dedicated = dedicated_requirements.prefersDedicatedAllocation;
		allocation_desc.requires_dedicated = dedicated_requirements.requiresDedicatedAllocation;

		Opal_Result opal_result = vulkan_deviceAllocateMemory(device_ptr, &allocation_desc, &allocation);
		if (opal_result != OPAL_SUCCESS)
		{
			device_ptr->vk.vkDestroyImage(vulkan_device, vulkan_image, NULL);
			return opal_result;
		}

		// bind memory
		result = device_ptr->vk.vkBindImageMemory(vulkan_device, vulkan_image, allocation.memory, allocation.offset);
		if (result != VK_SUCCESS)
		{
			device_ptr->vk.vkDestroyImage(vulkan_device, vulkan_image, NULL);
			vulkan_allocatorFreeMemory(device_ptr, allocation);
			return OPAL_VULKAN_ERROR;
		}
	}

	// create opal struct
	Vulkan_Image result = {0};
	result.image = vulkan_image;
	result.width = desc->width;
	result.height = desc->height;
	result.depth = desc->depth;
	result.mip_count = image_info.mipLevels;
	result.layer_count = image_info.arrayLayers;
#if OPAL_HAS_VMA
	result.vma_allocation = vma_allocation;
#endif
	result.allocation = allocation;
	result.type = image_info.imageType;
	result.aspect_mask = vulkan_helperToImageAspectMask(desc->format);
	result.usage = desc->usage;
	result.format = desc->format;
	result.swapchain_image = VK_FALSE;

	*texture = (Opal_Texture)opal_poolAddElement(&device_ptr->images, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateTextureView(Opal_Device this, const Opal_TextureViewDesc *desc, Opal_TextureView *texture_view)
{
	assert(this);
	assert(desc);
	assert(texture_view);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	Vulkan_Image *image_ptr = (Vulkan_Image *)opal_poolGetElement(&device_ptr->images, (Opal_PoolHandle)desc->texture);
	assert(image_ptr);
	assert(image_ptr->swapchain_image == VK_FALSE);

	VkImageView vulkan_image_view = VK_NULL_HANDLE;

	VkImageViewCreateInfo image_view_info = {0};
	image_view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	image_view_info.image = image_ptr->image;
	image_view_info.viewType = vulkan_helperToImageViewType(desc->type);
	image_view_info.format = vulkan_helperToImageFormat(image_ptr->format);
	image_view_info.components.r = VK_COMPONENT_SWIZZLE_R;
	image_view_info.components.g = VK_COMPONENT_SWIZZLE_G;
	image_view_info.components.b = VK_COMPONENT_SWIZZLE_B;
	image_view_info.components.a = VK_COMPONENT_SWIZZLE_A;
	image_view_info.subresourceRange.aspectMask = vulkan_helperToImagePlaneAspectMask(image_ptr->format, desc->base_plane, desc->plane_count);
	image_view_info.subresourceRange.baseArrayLayer = desc->base_layer;
	image_view_info.subresourceRange.layerCount = desc->layer_count;
	image_view_info.subresourceRange.baseMipLevel = desc->base_mip;
	image_view_info.subresourceRange.levelCount = desc->mip_count;

	VkResult vulkan_result = device_ptr->vk.vkCreateImageView(vulkan_device, &image_view_info, NULL, &vulkan_image_view);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	Vulkan_ImageView result = {0};
	result.image_view = vulkan_image_view;
	result.width = max(image_ptr->width >> desc->base_mip, 1);
	result.height = max(image_ptr->height >> desc->base_mip, 1);
	result.layer_count = desc->layer_count;
	result.aspect_mask = image_view_info.subresourceRange.aspectMask;
	result.format = image_ptr->format;
	result.swapchain_image = VK_FALSE;

	*texture_view = (Opal_TextureView)opal_poolAddElement(&device_ptr->image_views, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateSampler(Opal_Device this, const Opal_SamplerDesc *desc, Opal_Sampler *sampler)
{
	assert(this);
	assert(desc);
	assert(sampler);
	assert(desc->max_anisotropy >= 1 && desc->max_anisotropy <= 16);
	assert(desc->max_anisotropy == 1 || (desc->min_filter == OPAL_SAMPLER_FILTER_MODE_LINEAR && desc->mag_filter == OPAL_SAMPLER_FILTER_MODE_LINEAR && desc->mip_filter == OPAL_SAMPLER_FILTER_MODE_LINEAR));

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	VkSampler vulkan_sampler = VK_NULL_HANDLE;

	VkSamplerCreateInfo sampler_info = {0};
	sampler_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	sampler_info.magFilter = vulkan_helperToFilter(desc->mag_filter);
	sampler_info.minFilter = vulkan_helperToFilter(desc->min_filter);
	sampler_info.mipmapMode = vulkan_helperToSamplerMipmapMode(desc->mip_filter);
	sampler_info.addressModeU = vulkan_helperToSamplerAddressMode(desc->address_mode_u);
	sampler_info.addressModeV = vulkan_helperToSamplerAddressMode(desc->address_mode_v);
	sampler_info.addressModeW = vulkan_helperToSamplerAddressMode(desc->address_mode_w);
	sampler_info.anisotropyEnable = desc->max_anisotropy > 1;
	sampler_info.maxAnisotropy = (float)desc->max_anisotropy;
	sampler_info.compareEnable = desc->compare_enable;
	sampler_info.compareOp = vulkan_helperToCompareOp(desc->compare_op);
	sampler_info.minLod = desc->min_lod;
	sampler_info.maxLod = desc->max_lod;

	VkResult vulkan_result = device_ptr->vk.vkCreateSampler(vulkan_device, &sampler_info, NULL, &vulkan_sampler);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	Vulkan_Sampler result = {0};
	result.sampler = vulkan_sampler;

	*sampler = (Opal_Sampler)opal_poolAddElement(&device_ptr->samplers, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateAccelerationStructure(Opal_Device this, const Opal_AccelerationStructureDesc *desc, Opal_AccelerationStructure *acceleration_structure)
{
	assert(this);
	assert(desc);
	assert(acceleration_structure);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	VkBuffer vulkan_buffer = VK_NULL_HANDLE;

	VkBufferCreateInfo buffer_info = {0};
	buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	buffer_info.size = desc->size;
	buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	buffer_info.usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT_KHR;

	Vulkan_Allocation allocation = {0};

#ifdef OPAL_HAS_VMA
	VmaAllocation vma_allocation = VK_NULL_HANDLE;

	if (device_ptr->use_vma > 0)
	{
		VmaAllocationCreateInfo allocation_info = {0};
		allocation_info.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

		VkResult result = vmaCreateBuffer(device_ptr->vma_allocator, &buffer_info, &allocation_info, &vulkan_buffer, &vma_allocation, NULL);
		if (result != VK_SUCCESS)
			return OPAL_VULKAN_ERROR;
	}
	else
#endif
	{
		Opal_Result result = vulkan_createBuffer(device_ptr, &buffer_info, OPAL_ALLOCATION_MEMORY_TYPE_DEVICE_LOCAL, OPAL_ALLOCATION_HINT_AUTO, &vulkan_buffer, &allocation);
		if (result != OPAL_SUCCESS)
			return result;
	}

	VkAccelerationStructureKHR vulkan_acceleration_structure = VK_NULL_HANDLE;

	VkAccelerationStructureCreateInfoKHR acceleration_structure_info = {0};
	acceleration_structure_info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
	acceleration_structure_info.buffer = vulkan_buffer;
	acceleration_structure_info.size = desc->size;
	acceleration_structure_info.type = vulkan_helperToAccelerationStructureType(desc->type);

	VkBool32 success = VK_TRUE;
	VkResult vulkan_result = device_ptr->vk.vkCreateAccelerationStructureKHR(vulkan_device, &acceleration_structure_info, NULL, &vulkan_acceleration_structure);
	if (vulkan_result != VK_SUCCESS)
		success = VK_FALSE;

	Vulkan_AccelerationStructure result = {0};
	result.buffer = vulkan_buffer;
	result.allocation = allocation;
#if OPAL_HAS_VMA
	result.vma_allocation = vma_allocation;
#endif
	result.acceleration_structure = vulkan_acceleration_structure;

	if (success != VK_TRUE)
	{
		vulkan_destroyAccelerationStructure(device_ptr, &result);
		return OPAL_VULKAN_ERROR;
	}

	VkAccelerationStructureDeviceAddressInfoKHR address_info = {0};
	address_info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
	address_info.accelerationStructure = vulkan_acceleration_structure;
	
	result.device_address = device_ptr->vk.vkGetAccelerationStructureDeviceAddressKHR(vulkan_device, &address_info);

	*acceleration_structure = (Opal_Sampler)opal_poolAddElement(&device_ptr->acceleration_structures, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateShaderBindingTable(Opal_Device this, Opal_RaytracePipeline pipeline, Opal_ShaderBindingTable *shader_binding_table)
{
	assert(this);
	assert(pipeline);
	assert(shader_binding_table);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	Vulkan_ShaderBindingTable result = {0};
	result.pipeline = pipeline;

	*shader_binding_table = (Opal_Sampler)opal_poolAddElement(&device_ptr->shader_binding_tables, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateCommandAllocator(Opal_Device this, Opal_Queue queue, Opal_CommandAllocator *command_allocator)
{
	assert(this);
	assert(command_allocator);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	Vulkan_Queue *queue_ptr = (Vulkan_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)queue);
	assert(queue_ptr);

	VkCommandPool vulkan_command_pool = VK_NULL_HANDLE;

	VkCommandPoolCreateInfo command_pool_info = {0};
	command_pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	command_pool_info.queueFamilyIndex = queue_ptr->family_index;

	VkResult vulkan_result = device_ptr->vk.vkCreateCommandPool(vulkan_device, &command_pool_info, NULL, &vulkan_command_pool);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	Vulkan_CommandAllocator result = {0};
	result.pool = vulkan_command_pool;

	*command_allocator = (Opal_CommandAllocator)opal_poolAddElement(&device_ptr->command_allocators, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateCommandBuffer(Opal_Device this, Opal_CommandAllocator command_allcoator, Opal_CommandBuffer *command_buffer)
{
	assert(this);
	assert(command_allcoator);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;
	VkCommandBuffer vulkan_command_buffer = VK_NULL_HANDLE;

	Vulkan_CommandAllocator *command_allocator_ptr = (Vulkan_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, (Opal_PoolHandle)command_allcoator);
	assert(command_allocator_ptr);

	VkCommandBufferAllocateInfo command_buffer_info = {0};
	command_buffer_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	command_buffer_info.commandPool = command_allocator_ptr->pool;
	command_buffer_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	command_buffer_info.commandBufferCount = 1;

	VkResult vulkan_result = device_ptr->vk.vkAllocateCommandBuffers(vulkan_device, &command_buffer_info, &vulkan_command_buffer);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	Vulkan_CommandBuffer result = {0};
	result.command_buffer = vulkan_command_buffer;
	result.command_allocator = command_allcoator;

	// TODO: add handle to Vulkan_CommandAllocator instance

	*command_buffer = (Opal_CommandBuffer)opal_poolAddElement(&device_ptr->command_buffers, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateShader(Opal_Device this, const Opal_ShaderDesc *desc, Opal_Shader *shader)
{
	assert(this);
	assert(desc);
	assert(shader);
	assert(desc->type == OPAL_SHADER_SOURCE_TYPE_SPIRV_BINARY);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	VkShaderModule vulkan_shader = VK_NULL_HANDLE;

	VkShaderModuleCreateInfo shader_info = {0};
	shader_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	shader_info.pCode = desc->data;
	shader_info.codeSize = desc->size;

	VkResult vulkan_result = device_ptr->vk.vkCreateShaderModule(vulkan_device, &shader_info, NULL, &vulkan_shader);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	Vulkan_Shader result = {0};
	result.shader = vulkan_shader;

	*shader = (Opal_Shader)opal_poolAddElement(&device_ptr->shaders, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateDescriptorHeap(Opal_Device this, const Opal_DescriptorHeapDesc *desc, Opal_DescriptorHeap *descriptor_heap)
{
	assert(this);
	assert(desc);
	assert(descriptor_heap);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	VkBuffer vulkan_buffer = VK_NULL_HANDLE;

	uint32_t num_descriptors = desc->num_resource_descriptors + desc->num_sampler_descriptors;
	// TODO: check current buffer size agains samplerDescriptorBufferAddressSpaceSize or resourceDescriptorBufferAddressSpaceSize
	//       depending on descriptor heap type

	VkBufferCreateInfo buffer_info = {0};
	buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	buffer_info.size = num_descriptors * alignUpul(device_ptr->max_descriptor_size, device_ptr->descriptor_buffer_properties.descriptorBufferOffsetAlignment);
	buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	buffer_info.usage = 0;

	if (desc->num_resource_descriptors > 0)
		buffer_info.usage |= VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT;

	if (desc->num_sampler_descriptors > 0)
		buffer_info.usage |= VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT;

	// TODO: ideally, we should check buffer_device_address feature availability and skip this if it's not present
	buffer_info.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT_KHR;

	Vulkan_Allocation allocation = {0};
	uint8_t *buffer_ptr = NULL;

#ifdef OPAL_HAS_VMA
	VmaAllocation vma_allocation = VK_NULL_HANDLE;

	if (device_ptr->use_vma > 0)
	{
		VmaAllocationCreateInfo allocation_info = {0};
		allocation_info.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
		allocation_info.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

		VkResult result = vmaCreateBuffer(device_ptr->vma_allocator, &buffer_info, &allocation_info, &vulkan_buffer, &vma_allocation, NULL);
		if (result != VK_SUCCESS)
			return OPAL_VULKAN_ERROR;

		VmaAllocationInfo vma_allocation_info = {0};
		vmaGetAllocationInfo(device_ptr->vma_allocator, vma_allocation, &vma_allocation_info);

		buffer_ptr = vma_allocation_info.pMappedData;
	}
	else
#endif
	{
		// create buffer
		VkResult result = device_ptr->vk.vkCreateBuffer(vulkan_device, &buffer_info, NULL, &vulkan_buffer);
		if (result != VK_SUCCESS)
			return OPAL_VULKAN_ERROR;

		// get memory requirements
		VkMemoryRequirements2 memory_requirements = {0};
		VkMemoryDedicatedRequirements dedicated_requirements = {0};

		VkBufferMemoryRequirementsInfo2 memory_info = {0};
		memory_info.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;
		memory_info.buffer = vulkan_buffer;

		dedicated_requirements.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;

		memory_requirements.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
		memory_requirements.pNext = &dedicated_requirements;
		device_ptr->vk.vkGetBufferMemoryRequirements2(vulkan_device, &memory_info, &memory_requirements);

		// fill allocation info
		Vulkan_AllocationDesc allocation_desc = {0};
		allocation_desc.size = memory_requirements.memoryRequirements.size;
		allocation_desc.alignment = memory_requirements.memoryRequirements.alignment;
		allocation_desc.memory_type_bits = memory_requirements.memoryRequirements.memoryTypeBits;
		allocation_desc.required_flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
		allocation_desc.preferred_flags = 0;
		allocation_desc.not_preferred_flags = VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
		allocation_desc.resource_type = VULKAN_RESOURCE_TYPE_LINEAR;
		allocation_desc.hint = OPAL_ALLOCATION_HINT_AUTO;
		allocation_desc.prefers_dedicated = dedicated_requirements.prefersDedicatedAllocation;
		allocation_desc.requires_dedicated = dedicated_requirements.requiresDedicatedAllocation;

		Opal_Result opal_result = vulkan_deviceAllocateMemory(device_ptr, &allocation_desc, &allocation);
		if (opal_result != OPAL_SUCCESS)
		{
			device_ptr->vk.vkDestroyBuffer(vulkan_device, vulkan_buffer, NULL);
			return opal_result;
		}

		// bind memory
		result = device_ptr->vk.vkBindBufferMemory(vulkan_device, vulkan_buffer, allocation.memory, allocation.offset);
		if (result != VK_SUCCESS)
		{
			device_ptr->vk.vkDestroyBuffer(vulkan_device, vulkan_buffer, NULL);
			vulkan_allocatorFreeMemory(device_ptr, allocation);
			return OPAL_VULKAN_ERROR;
		}

		// map memory
		opal_result = vulkan_allocatorMapMemory(device_ptr, allocation, &buffer_ptr);
		if (opal_result != OPAL_SUCCESS)
		{
			device_ptr->vk.vkDestroyBuffer(vulkan_device, vulkan_buffer, NULL);
			vulkan_allocatorFreeMemory(device_ptr, allocation);
			return opal_result;
		}
	}

	// TODO: ideally, we should check buffer_device_address feature availability and skip this if it's not present
	VkBufferDeviceAddressInfoKHR buffer_address_info = {0};
	buffer_address_info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO_KHR;
	buffer_address_info.buffer = vulkan_buffer;

	VkDeviceAddress device_address = device_ptr->vk.vkGetBufferDeviceAddressKHR(vulkan_device, &buffer_address_info);

	// create opal struct
	Vulkan_DescriptorHeap result = {0};
	result.buffer = vulkan_buffer;
	result.usage = buffer_info.usage;
	result.buffer_ptr = buffer_ptr;
#if OPAL_HAS_VMA
	result.vma_allocation = vma_allocation;
#endif
	result.allocation = allocation;
	result.device_address = device_address;

	uint32_t num_blocks = (uint32_t)(buffer_info.size / device_ptr->descriptor_buffer_properties.descriptorBufferOffsetAlignment);
	Opal_Result opal_result = opal_heapInitialize(&result.heap, num_blocks, num_blocks);
	assert(opal_result == OPAL_SUCCESS);

	*descriptor_heap = (Opal_DescriptorHeap)opal_poolAddElement(&device_ptr->descriptor_heaps, &result);
	return opal_result;
}

static Opal_Result vulkan_deviceCreateDescriptorSetLayout(Opal_Device this, const Opal_DescriptorSetLayoutDesc *desc, Opal_DescriptorSetLayout *descriptor_set_layout)
{
	assert(this);
	assert(desc);
	assert(desc->num_entries > 0);
	assert(desc->entries);
	assert(descriptor_set_layout);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	uint32_t num_entries = desc->num_entries;
	const Opal_DescriptorSetLayoutEntry *entries = desc->entries;
	uint32_t dynamic = (desc->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0;

	if (dynamic)
	{
		if (num_entries > device_ptr->max_dynamic_buffers)
			return OPAL_NOT_SUPPORTED;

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

		if (num_uniform_buffers > device_ptr->max_dynamic_uniform_buffers)
			return OPAL_NOT_SUPPORTED;

		if (num_storage_buffers > device_ptr->max_dynamic_storage_buffers)
			return OPAL_NOT_SUPPORTED;
	}

	VkDescriptorSetLayout vulkan_set_layout = VK_NULL_HANDLE;

	VkDescriptorSetLayoutCreateInfo set_layout_info = {0};
	set_layout_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	set_layout_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;

	if (dynamic)
		set_layout_info.flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;

	VkDescriptorSetLayoutBinding *vulkan_entries = NULL;
	vulkan_entries = (VkDescriptorSetLayoutBinding *)malloc(sizeof(VkDescriptorSetLayoutBinding) * num_entries);
	memset(vulkan_entries, 0, sizeof(VkDescriptorSetLayoutBinding) * num_entries);

	for (uint32_t i = 0; i < num_entries; ++i)
	{
		const Opal_DescriptorSetLayoutEntry *entry = &entries[i];
		VkDescriptorSetLayoutBinding *vulkan_entry = &vulkan_entries[i];

		vulkan_entry->binding = entry->binding;
		vulkan_entry->descriptorCount = 1;
		vulkan_entry->descriptorType = vulkan_helperToDescriptorType(entry->type);
		vulkan_entry->pImmutableSamplers = NULL;
		vulkan_entry->stageFlags = vulkan_helperToShaderStageFlags(entry->visibility);

		assert(vulkan_entry->descriptorType != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || entry->texture_format != OPAL_TEXTURE_FORMAT_UNDEFINED);
		assert(vulkan_entry->descriptorType != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || entry->texture_format != OPAL_TEXTURE_FORMAT_UNDEFINED);
	}

	qsort(vulkan_entries, num_entries, sizeof(VkDescriptorSetLayoutBinding), vulkan_compareBindings);

	set_layout_info.pBindings = vulkan_entries;
	set_layout_info.bindingCount = num_entries;

	VkResult vulkan_result = device_ptr->vk.vkCreateDescriptorSetLayout(vulkan_device, &set_layout_info, NULL, &vulkan_set_layout);

	if (vulkan_result != VK_SUCCESS)
	{
		free(vulkan_entries);
		return OPAL_VULKAN_ERROR;
	}

	VkDeviceSize *vulkan_offsets = NULL;
	VkDeviceSize size = 0;
	uint32_t num_blocks = 0;

	if (!dynamic)
	{
		vulkan_offsets = (VkDeviceSize *)malloc(sizeof(VkDeviceSize) * num_entries);

		for (uint32_t i = 0; i < num_entries; ++i)
			device_ptr->vk.vkGetDescriptorSetLayoutBindingOffsetEXT(vulkan_device, vulkan_set_layout, vulkan_entries[i].binding, &vulkan_offsets[i]);

		device_ptr->vk.vkGetDescriptorSetLayoutSizeEXT(vulkan_device, vulkan_set_layout, &size);

		VkDeviceSize alignment = device_ptr->descriptor_buffer_properties.descriptorBufferOffsetAlignment;
		num_blocks = (uint32_t)(alignUpul(size, alignment) / alignment);
	}

	Vulkan_DescriptorSetLayout result = {0};
	result.layout = vulkan_set_layout;
	result.num_blocks = num_blocks;
	result.num_entries = num_entries;
	result.entries = vulkan_entries;
	result.offsets = vulkan_offsets;
	result.flags = desc->flags;

	*descriptor_set_layout = (Opal_DescriptorSetLayout)opal_poolAddElement(&device_ptr->descriptor_set_layouts, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreatePipelineLayout(Opal_Device this, const Opal_PipelineLayoutDesc *desc, Opal_PipelineLayout *pipeline_layout)
{
	assert(this);
	assert(desc);
	assert(desc->num_descriptor_set_layouts == 0 || desc->descriptor_set_layouts);
	assert(pipeline_layout);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	uint32_t num_static_set_layouts = desc->num_descriptor_set_layouts;
	uint32_t num_set_layouts = num_static_set_layouts;
	uint32_t dynamic_set_index = UINT32_MAX;

	if (desc->dynamic_descriptor_set_layout != OPAL_NULL_HANDLE)
		dynamic_set_index = num_set_layouts++;

	VkDescriptorSetLayout *set_layouts = NULL;

	if (num_set_layouts > 0)
	{
		opal_bumpReset(&device_ptr->bump);
		opal_bumpAlloc(&device_ptr->bump, sizeof(VkDescriptorSetLayout) * num_set_layouts);

		set_layouts = (VkDescriptorSetLayout *)device_ptr->bump.data;
		memset(set_layouts, 0, sizeof(VkDescriptorSetLayout) * num_set_layouts);
	}

	for (uint32_t i = 0; i < num_static_set_layouts; ++i)
	{
		Opal_DescriptorSetLayout layout = desc->descriptor_set_layouts[i];

		Vulkan_DescriptorSetLayout *layout_ptr = (Vulkan_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)layout);
		assert(layout_ptr);
		assert((layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) == 0);

		set_layouts[i] = layout_ptr->layout;
	}

	if (desc->dynamic_descriptor_set_layout != OPAL_NULL_HANDLE)
	{
		Opal_DescriptorSetLayout layout = desc->dynamic_descriptor_set_layout;

		Vulkan_DescriptorSetLayout *layout_ptr = (Vulkan_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)layout);
		assert(layout_ptr);
		assert((layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0);

		set_layouts[dynamic_set_index] = layout_ptr->layout;
	}

	VkPipelineLayout vulkan_pipeline_layout = VK_NULL_HANDLE;

	VkPipelineLayoutCreateInfo pipeline_layout_info = {0};
	pipeline_layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	pipeline_layout_info.setLayoutCount = num_set_layouts;
	pipeline_layout_info.pSetLayouts = set_layouts;

	VkResult vulkan_result = device_ptr->vk.vkCreatePipelineLayout(vulkan_device, &pipeline_layout_info, NULL, &vulkan_pipeline_layout);

	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	Vulkan_PipelineLayout result = {0};
	result.layout = vulkan_pipeline_layout;
	result.dynamic_set_index = dynamic_set_index;

	*pipeline_layout = (Opal_PipelineLayout)opal_poolAddElement(&device_ptr->pipeline_layouts, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateGraphicsPipeline(Opal_Device this, const Opal_GraphicsPipelineDesc *desc, Opal_GraphicsPipeline *pipeline)
{
	assert(this);
	assert(desc);
	assert(desc->vertex_function.shader);
	assert(desc->vertex_function.name);
	assert(desc->pipeline_layout);
	assert(pipeline);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	// pipeline layout
	Vulkan_PipelineLayout *pipeline_layout_ptr = (Vulkan_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)desc->pipeline_layout);
	assert(pipeline_layout_ptr);

	VkPipelineLayout vulkan_pipeline_layout = pipeline_layout_ptr->layout;
	VkPipeline vulkan_pipeline = VK_NULL_HANDLE;
	VkPipelineCache vulkan_pipeline_cache = VK_NULL_HANDLE;

	// shaders
	Opal_Shader shaders[5] =
	{
		desc->vertex_function.shader,
		desc->tessellation_control_function.shader,
		desc->tessellation_evaluation_function.shader,
		desc->geometry_function.shader,
		desc->fragment_function.shader,
	};

	const char *names[5] =
	{
		desc->vertex_function.name,
		desc->tessellation_control_function.name,
		desc->tessellation_evaluation_function.name,
		desc->geometry_function.name,
		desc->fragment_function.name,
	};

	VkShaderStageFlagBits shader_stages[5] =
	{
		VK_SHADER_STAGE_VERTEX_BIT,
		VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
		VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
		VK_SHADER_STAGE_GEOMETRY_BIT,
		VK_SHADER_STAGE_FRAGMENT_BIT,
	};

	VkPipelineShaderStageCreateInfo shader_infos[5];
	uint32_t num_shaders = 0;

	for (uint32_t i = 0; i < 5; ++i)
	{
		Vulkan_Shader *shader_ptr = (Vulkan_Shader *)opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)shaders[i]);
		if (shader_ptr == NULL)
			continue;

		shader_infos[num_shaders].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		shader_infos[num_shaders].pNext = NULL;
		shader_infos[num_shaders].flags = 0;
		shader_infos[num_shaders].stage = shader_stages[i];
		shader_infos[num_shaders].module = shader_ptr->shader;
		shader_infos[num_shaders].pName = names[i];
		shader_infos[num_shaders].pSpecializationInfo = NULL;
		num_shaders++;
	}

	// vertex input state
	VkPipelineVertexInputStateCreateInfo vertex_input = {0};
	vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

	uint32_t num_vertex_attributes = 0;
	for (uint32_t i = 0; i < desc->num_vertex_streams; ++i)
		num_vertex_attributes += desc->vertex_streams[i].num_vertex_attributes;

	opal_bumpReset(&device_ptr->bump);
	uint32_t vertex_streams_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkVertexInputBindingDescription) * desc->num_vertex_streams);
	uint32_t vertex_attributes_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkVertexInputAttributeDescription) * num_vertex_attributes);

	VkVertexInputBindingDescription *vertex_streams = (VkVertexInputBindingDescription *)(device_ptr->bump.data + vertex_streams_offset);
	VkVertexInputAttributeDescription *vertex_attributes = (VkVertexInputAttributeDescription *)(device_ptr->bump.data + vertex_attributes_offset);

	uint32_t num_attributes = 0;
	for (uint32_t i = 0; i < desc->num_vertex_streams; ++i)
	{
		const Opal_VertexStream *vertex_stream = &desc->vertex_streams[i];
		for (uint32_t j = 0; j < vertex_stream->num_vertex_attributes; ++j)
		{
			const Opal_VertexAttribute *vertex_attribute = &vertex_stream->attributes[j];

			vertex_attributes[num_attributes].location = num_attributes;
			vertex_attributes[num_attributes].binding = i;
			vertex_attributes[num_attributes].format = vulkan_helperToVertexFormat(vertex_attribute->format);
			vertex_attributes[num_attributes].offset = vertex_attribute->offset;
			num_attributes++;
		}

		vertex_streams[i].binding = i;
		vertex_streams[i].stride = vertex_stream->stride;
		vertex_streams[i].inputRate = vulkan_helperToVertexInputRate(vertex_stream->rate);
	}

	vertex_input.vertexBindingDescriptionCount = desc->num_vertex_streams;
	vertex_input.pVertexBindingDescriptions = vertex_streams;
	vertex_input.vertexAttributeDescriptionCount = num_attributes;
	vertex_input.pVertexAttributeDescriptions = vertex_attributes;

	// input assembly state
	VkPipelineInputAssemblyStateCreateInfo input_assembly = {0};
	input_assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	input_assembly.topology = vulkan_helperToPrimitiveTopology(desc->primitive_type);

	if (desc->primitive_type == OPAL_PRIMITIVE_TYPE_LINE_STRIP || desc->primitive_type == OPAL_PRIMITIVE_TYPE_TRIANGLE_STRIP)
		input_assembly.primitiveRestartEnable = VK_TRUE;

	// viewport state
	VkViewport default_viewport = {0};
	VkRect2D default_scissor = {0};

	VkPipelineViewportStateCreateInfo viewport = {0};
	viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	viewport.viewportCount = 1;
	viewport.pViewports = &default_viewport;
	viewport.scissorCount = 1;
	viewport.pScissors = &default_scissor;

	// tessellation state
	VkPipelineTessellationStateCreateInfo tessellation = {0};
	tessellation.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
	tessellation.patchControlPoints = vulkan_helperToPatchControlPoints(desc->primitive_type);

	// rasterization state
	VkPipelineRasterizationStateCreateInfo rasterization = {0};
	rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rasterization.polygonMode = VK_POLYGON_MODE_FILL;
	rasterization.cullMode = vulkan_helperToCullMode(desc->cull_mode);
	rasterization.frontFace = vulkan_helperToFrontFace(desc->front_face);
	rasterization.lineWidth = 1.0f;

	// multisample state
	VkPipelineMultisampleStateCreateInfo multisample = {0};
	multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisample.rasterizationSamples = vulkan_helperToSamples(desc->rasterization_samples);

	// depstencil state
	VkPipelineDepthStencilStateCreateInfo depth_stencil = {0};
	depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	depth_stencil.depthTestEnable = desc->depth_enable;
	depth_stencil.depthWriteEnable = desc->depth_write;
	depth_stencil.depthCompareOp = vulkan_helperToCompareOp(desc->depth_compare_op);
	depth_stencil.stencilTestEnable = desc->stencil_enable;
	depth_stencil.front.failOp = vulkan_helperToStencilOp(desc->stencil_front.fail_op);
	depth_stencil.front.depthFailOp = vulkan_helperToStencilOp(desc->stencil_front.depth_fail_op);
	depth_stencil.front.passOp = vulkan_helperToStencilOp(desc->stencil_front.pass_op);
	depth_stencil.front.compareOp = vulkan_helperToCompareOp(desc->stencil_front.compare_op);
	depth_stencil.front.compareMask = desc->stencil_read_mask;
	depth_stencil.front.writeMask = desc->stencil_write_mask;
	depth_stencil.back.failOp = vulkan_helperToStencilOp(desc->stencil_back.fail_op);
	depth_stencil.back.depthFailOp = vulkan_helperToStencilOp(desc->stencil_back.depth_fail_op);
	depth_stencil.back.passOp = vulkan_helperToStencilOp(desc->stencil_back.pass_op);
	depth_stencil.back.compareOp = vulkan_helperToCompareOp(desc->stencil_back.compare_op);
	depth_stencil.back.compareMask = desc->stencil_read_mask;
	depth_stencil.back.writeMask = desc->stencil_write_mask;

	// colorblend state
	VkPipelineColorBlendAttachmentState blend_states[8];
	for (uint32_t i = 0; i < desc->num_color_attachments; ++i)
	{
		VkPipelineColorBlendAttachmentState *blend_state = &blend_states[i];
		const Opal_BlendState *opal_blend_state = &desc->color_blend_states[i];

		blend_state->blendEnable = opal_blend_state->enable;
		blend_state->srcColorBlendFactor = vulkan_helperToBlendFactor(opal_blend_state->src_color);
		blend_state->dstColorBlendFactor = vulkan_helperToBlendFactor(opal_blend_state->dst_color);
		blend_state->colorBlendOp = vulkan_helperToBlendOp(opal_blend_state->color_op);
		blend_state->srcAlphaBlendFactor = vulkan_helperToBlendFactor(opal_blend_state->src_alpha);
		blend_state->dstAlphaBlendFactor = vulkan_helperToBlendFactor(opal_blend_state->dst_alpha);
		blend_state->alphaBlendOp = vulkan_helperToBlendOp(opal_blend_state->alpha_op);
		blend_state->colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	}

	VkPipelineColorBlendStateCreateInfo blend = {0};
	blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	blend.attachmentCount = desc->num_color_attachments;
	blend.pAttachments = blend_states;

	// dynamic state
	VkDynamicState dynamic_states[2] =
	{
		VK_DYNAMIC_STATE_VIEWPORT,
		VK_DYNAMIC_STATE_SCISSOR,
	};

	VkPipelineDynamicStateCreateInfo dynamic = {0};
	dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynamic.dynamicStateCount = 2;
	dynamic.pDynamicStates = dynamic_states;

	// dynamic rendering extension
	VkFormat color_attachment_formats[8];

	for (uint32_t i = 0; i < desc->num_color_attachments; ++i)
		color_attachment_formats[i] = vulkan_helperToImageFormat(desc->color_attachment_formats[i]);

	VkPipelineRenderingCreateInfoKHR dynamic_rendering_info = {0};
	dynamic_rendering_info.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
	dynamic_rendering_info.colorAttachmentCount = desc->num_color_attachments;
	dynamic_rendering_info.pColorAttachmentFormats = color_attachment_formats;

	if (desc->depth_stencil_attachment_format)
	{
		Opal_TextureFormat depth_stencil_format = *desc->depth_stencil_attachment_format;
		VkImageAspectFlags aspect_mask = vulkan_helperToImageAspectMask(depth_stencil_format);

		dynamic_rendering_info.depthAttachmentFormat = vulkan_helperToImageFormat(depth_stencil_format);
		if (aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT)
			dynamic_rendering_info.stencilAttachmentFormat = vulkan_helperToImageFormat(depth_stencil_format);
	}

	// pipeline
	VkGraphicsPipelineCreateInfo pipeline_info = {0};
	pipeline_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipeline_info.flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
	pipeline_info.stageCount = num_shaders;
	pipeline_info.pStages = shader_infos;
	pipeline_info.pVertexInputState = &vertex_input;
	pipeline_info.pInputAssemblyState = &input_assembly;
	pipeline_info.pTessellationState = &tessellation;
	pipeline_info.pViewportState = &viewport;
	pipeline_info.pRasterizationState = &rasterization;
	pipeline_info.pMultisampleState = &multisample;
	pipeline_info.pDepthStencilState = &depth_stencil;
	pipeline_info.pColorBlendState = &blend;
	pipeline_info.pDynamicState = &dynamic;
	pipeline_info.layout = vulkan_pipeline_layout;
	pipeline_info.pNext = &dynamic_rendering_info;

	VkResult vulkan_result = device_ptr->vk.vkCreateGraphicsPipelines(vulkan_device, vulkan_pipeline_cache, 1, &pipeline_info, NULL, &vulkan_pipeline);

	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	Vulkan_GraphicsPipeline result = {0};
	result.pipeline = vulkan_pipeline;

	*pipeline = (Opal_GraphicsPipeline)opal_poolAddElement(&device_ptr->graphics_pipelines, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateMeshletPipeline(Opal_Device this, const Opal_MeshletPipelineDesc *desc, Opal_GraphicsPipeline *pipeline)
{
	assert(this);
	assert(desc);
	assert(desc->mesh_function.shader);
	assert(desc->mesh_function.name);
	assert(desc->fragment_function.shader);
	assert(desc->fragment_function.name);
	assert(desc->pipeline_layout);
	assert(pipeline);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	// pipeline layout
	Vulkan_PipelineLayout *pipeline_layout_ptr = (Vulkan_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)desc->pipeline_layout);
	assert(pipeline_layout_ptr);

	VkPipelineLayout vulkan_pipeline_layout = pipeline_layout_ptr->layout;
	VkPipeline vulkan_pipeline = VK_NULL_HANDLE;
	VkPipelineCache vulkan_pipeline_cache = VK_NULL_HANDLE;

	// shaders
	Opal_Shader shaders[3] =
	{
		desc->mesh_function.shader,
		desc->task_function.shader,
		desc->fragment_function.shader,
	};

	const char *names[3] =
	{
		desc->mesh_function.name,
		desc->task_function.name,
		desc->fragment_function.name,
	};

	VkShaderStageFlagBits shader_stages[3] =
	{
		VK_SHADER_STAGE_MESH_BIT_EXT,
		VK_SHADER_STAGE_TASK_BIT_EXT,
		VK_SHADER_STAGE_FRAGMENT_BIT,
	};

	VkPipelineShaderStageCreateInfo shader_infos[3];
	uint32_t num_shaders = 0;

	for (uint32_t i = 0; i < 3; ++i)
	{
		Vulkan_Shader *shader_ptr = (Vulkan_Shader *)opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)shaders[i]);
		if (shader_ptr == NULL)
			continue;

		shader_infos[num_shaders].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		shader_infos[num_shaders].pNext = NULL;
		shader_infos[num_shaders].flags = 0;
		shader_infos[num_shaders].stage = shader_stages[i];
		shader_infos[num_shaders].module = shader_ptr->shader;
		shader_infos[num_shaders].pName = names[i];
		shader_infos[num_shaders].pSpecializationInfo = NULL;
		num_shaders++;
	}


	// viewport state
	VkViewport default_viewport = {0};
	VkRect2D default_scissor = {0};

	VkPipelineViewportStateCreateInfo viewport = {0};
	viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	viewport.viewportCount = 1;
	viewport.pViewports = &default_viewport;
	viewport.scissorCount = 1;
	viewport.pScissors = &default_scissor;

	// rasterization state
	VkPipelineRasterizationStateCreateInfo rasterization = {0};
	rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rasterization.polygonMode = VK_POLYGON_MODE_FILL;
	rasterization.cullMode = vulkan_helperToCullMode(desc->cull_mode);
	rasterization.frontFace = vulkan_helperToFrontFace(desc->front_face);
	rasterization.lineWidth = 1.0f;

	// multisample state
	VkPipelineMultisampleStateCreateInfo multisample = {0};
	multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisample.rasterizationSamples = vulkan_helperToSamples(desc->rasterization_samples);

	// depstencil state
	VkPipelineDepthStencilStateCreateInfo depth_stencil = {0};
	depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	depth_stencil.depthTestEnable = desc->depth_enable;
	depth_stencil.depthWriteEnable = desc->depth_write;
	depth_stencil.depthCompareOp = vulkan_helperToCompareOp(desc->depth_compare_op);
	depth_stencil.stencilTestEnable = desc->stencil_enable;
	depth_stencil.front.failOp = vulkan_helperToStencilOp(desc->stencil_front.fail_op);
	depth_stencil.front.depthFailOp = vulkan_helperToStencilOp(desc->stencil_front.depth_fail_op);
	depth_stencil.front.passOp = vulkan_helperToStencilOp(desc->stencil_front.pass_op);
	depth_stencil.front.compareOp = vulkan_helperToCompareOp(desc->stencil_front.compare_op);
	depth_stencil.front.compareMask = desc->stencil_read_mask;
	depth_stencil.front.writeMask = desc->stencil_write_mask;
	depth_stencil.back.failOp = vulkan_helperToStencilOp(desc->stencil_back.fail_op);
	depth_stencil.back.depthFailOp = vulkan_helperToStencilOp(desc->stencil_back.depth_fail_op);
	depth_stencil.back.passOp = vulkan_helperToStencilOp(desc->stencil_back.pass_op);
	depth_stencil.back.compareOp = vulkan_helperToCompareOp(desc->stencil_back.compare_op);
	depth_stencil.back.compareMask = desc->stencil_read_mask;
	depth_stencil.back.writeMask = desc->stencil_write_mask;

	// colorblend state
	VkPipelineColorBlendAttachmentState blend_states[8];
	for (uint32_t i = 0; i < desc->num_color_attachments; ++i)
	{
		VkPipelineColorBlendAttachmentState *blend_state = &blend_states[i];
		const Opal_BlendState *opal_blend_state = &desc->color_blend_states[i];

		blend_state->blendEnable = opal_blend_state->enable;
		blend_state->srcColorBlendFactor = vulkan_helperToBlendFactor(opal_blend_state->src_color);
		blend_state->dstColorBlendFactor = vulkan_helperToBlendFactor(opal_blend_state->dst_color);
		blend_state->colorBlendOp = vulkan_helperToBlendOp(opal_blend_state->color_op);
		blend_state->srcAlphaBlendFactor = vulkan_helperToBlendFactor(opal_blend_state->src_alpha);
		blend_state->dstAlphaBlendFactor = vulkan_helperToBlendFactor(opal_blend_state->dst_alpha);
		blend_state->alphaBlendOp = vulkan_helperToBlendOp(opal_blend_state->alpha_op);
		blend_state->colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	}

	VkPipelineColorBlendStateCreateInfo blend = {0};
	blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	blend.attachmentCount = desc->num_color_attachments;
	blend.pAttachments = blend_states;

	// dynamic state
	VkDynamicState dynamic_states[2] =
	{
		VK_DYNAMIC_STATE_VIEWPORT,
		VK_DYNAMIC_STATE_SCISSOR,
	};

	VkPipelineDynamicStateCreateInfo dynamic = {0};
	dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynamic.dynamicStateCount = 2;
	dynamic.pDynamicStates = dynamic_states;

	// dynamic rendering extension
	VkFormat color_attachment_formats[8];

	for (uint32_t i = 0; i < desc->num_color_attachments; ++i)
		color_attachment_formats[i] = vulkan_helperToImageFormat(desc->color_attachment_formats[i]);

	VkPipelineRenderingCreateInfoKHR dynamic_rendering_info = {0};
	dynamic_rendering_info.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
	dynamic_rendering_info.colorAttachmentCount = desc->num_color_attachments;
	dynamic_rendering_info.pColorAttachmentFormats = color_attachment_formats;

	if (desc->depth_stencil_attachment_format)
	{
		Opal_TextureFormat depth_stencil_format = *desc->depth_stencil_attachment_format;
		VkImageAspectFlags aspect_mask = vulkan_helperToImageAspectMask(depth_stencil_format);

		dynamic_rendering_info.depthAttachmentFormat = vulkan_helperToImageFormat(depth_stencil_format);
		if (aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT)
			dynamic_rendering_info.stencilAttachmentFormat = vulkan_helperToImageFormat(depth_stencil_format);
	}

	// pipeline
	VkGraphicsPipelineCreateInfo pipeline_info = {0};
	pipeline_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipeline_info.flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
	pipeline_info.stageCount = num_shaders;
	pipeline_info.pStages = shader_infos;
	pipeline_info.pViewportState = &viewport;
	pipeline_info.pRasterizationState = &rasterization;
	pipeline_info.pMultisampleState = &multisample;
	pipeline_info.pDepthStencilState = &depth_stencil;
	pipeline_info.pColorBlendState = &blend;
	pipeline_info.pDynamicState = &dynamic;
	pipeline_info.layout = vulkan_pipeline_layout;
	pipeline_info.pNext = &dynamic_rendering_info;

	VkResult vulkan_result = device_ptr->vk.vkCreateGraphicsPipelines(vulkan_device, vulkan_pipeline_cache, 1, &pipeline_info, NULL, &vulkan_pipeline);

	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	Vulkan_GraphicsPipeline result = {0};
	result.pipeline = vulkan_pipeline;

	*pipeline = (Opal_GraphicsPipeline)opal_poolAddElement(&device_ptr->graphics_pipelines, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateComputePipeline(Opal_Device this, const Opal_ComputePipelineDesc *desc, Opal_ComputePipeline *pipeline)
{
	assert(this);
	assert(desc);
	assert(desc->compute_function.shader);
	assert(desc->compute_function.name);
	assert(desc->pipeline_layout);
	assert(pipeline);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	// pipeline layout
	Vulkan_PipelineLayout *pipeline_layout_ptr = (Vulkan_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)desc->pipeline_layout);
	assert(pipeline_layout_ptr);

	VkPipelineLayout vulkan_pipeline_layout = pipeline_layout_ptr->layout;
	VkPipeline vulkan_pipeline = VK_NULL_HANDLE;
	VkPipelineCache vulkan_pipeline_cache = VK_NULL_HANDLE;

	// shader
	Vulkan_Shader *shader_ptr = (Vulkan_Shader *)opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->compute_function.shader);
	assert(shader_ptr);

	// pipeline
	VkComputePipelineCreateInfo pipeline_info = {0};
	pipeline_info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	pipeline_info.flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
	pipeline_info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	pipeline_info.stage.pNext = NULL;
	pipeline_info.stage.flags = 0;
	pipeline_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	pipeline_info.stage.module = shader_ptr->shader;
	pipeline_info.stage.pName = desc->compute_function.name;
	pipeline_info.stage.pSpecializationInfo = NULL;
	pipeline_info.layout = vulkan_pipeline_layout;

	VkResult vulkan_result = device_ptr->vk.vkCreateComputePipelines(vulkan_device, vulkan_pipeline_cache, 1, &pipeline_info, NULL, &vulkan_pipeline);

	// error handling & result
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	Vulkan_ComputePipeline result = {0};
	result.pipeline = vulkan_pipeline;

	*pipeline = (Opal_ComputePipeline)opal_poolAddElement(&device_ptr->compute_pipelines, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateRaytracePipeline(Opal_Device this, const Opal_RaytracePipelineDesc *desc, Opal_RaytracePipeline *pipeline)
{
	// TODO: add support for desc->max_ray_payload_size & desc->max_hit_attribute_size

	assert(this);
	assert(desc);
	assert(pipeline);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	// pipeline layout
	Vulkan_PipelineLayout *pipeline_layout_ptr = (Vulkan_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, (Opal_PoolHandle)desc->pipeline_layout);
	assert(pipeline_layout_ptr);

	VkPipelineLayout vulkan_pipeline_layout = pipeline_layout_ptr->layout;
	VkPipeline vulkan_pipeline = VK_NULL_HANDLE;
	VkPipelineCache vulkan_pipeline_cache = VK_NULL_HANDLE;

	uint32_t max_shader_modules = desc->num_raygen_functions + desc->num_miss_functions + desc->num_intersection_functions * 3;
	uint32_t max_shader_groups = desc->num_raygen_functions + desc->num_miss_functions + desc->num_intersection_functions;

	opal_bumpReset(&device_ptr->bump);
	uint32_t shader_stages_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkPipelineShaderStageCreateInfo) * max_shader_modules);
	uint32_t shader_groups_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkRayTracingShaderGroupCreateInfoKHR) * max_shader_groups);

	VkPipelineShaderStageCreateInfo *shader_stages = (VkPipelineShaderStageCreateInfo *)(device_ptr->bump.data + shader_stages_offset);
	memset(shader_stages, 0, sizeof(VkPipelineShaderStageCreateInfo) * max_shader_modules);

	VkRayTracingShaderGroupCreateInfoKHR *shader_groups = (VkRayTracingShaderGroupCreateInfoKHR *)(device_ptr->bump.data + shader_groups_offset);
	memset(shader_groups, 0, sizeof(VkRayTracingShaderGroupCreateInfoKHR) * max_shader_groups);

	// TODO: add hashmap lookup to gather unique shader stages, now let's create shader stages with duplicates
	uint32_t current_shader_offset = 0;
	uint32_t current_group_offset = 0;

	for (uint32_t i = 0; i < desc->num_raygen_functions; ++i)
	{
		Vulkan_Shader *shader_ptr = opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->raygen_functions[i].shader);
		assert(shader_ptr);

		VkPipelineShaderStageCreateInfo *stage = &shader_stages[current_shader_offset];
		stage->sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stage->stage = VK_SHADER_STAGE_RAYGEN_BIT_KHR;
		stage->module = shader_ptr->shader;
		stage->pName = desc->raygen_functions[i].name;

		VkRayTracingShaderGroupCreateInfoKHR *group = &shader_groups[current_group_offset];
		group->sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
		group->type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
		group->generalShader = current_shader_offset;
		group->closestHitShader = VK_SHADER_UNUSED_KHR;
		group->anyHitShader = VK_SHADER_UNUSED_KHR;
		group->intersectionShader = VK_SHADER_UNUSED_KHR;

		current_shader_offset++;
		current_group_offset++;
	}

	for (uint32_t i = 0; i < desc->num_miss_functions; ++i)
	{
		Vulkan_Shader *shader_ptr = opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->miss_functions[i].shader);
		assert(shader_ptr);

		VkPipelineShaderStageCreateInfo *stage = &shader_stages[current_shader_offset];
		stage->sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stage->stage = VK_SHADER_STAGE_MISS_BIT_KHR;
		stage->module = shader_ptr->shader;
		stage->pName = desc->miss_functions[i].name;

		VkRayTracingShaderGroupCreateInfoKHR *group = &shader_groups[current_group_offset];
		group->sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
		group->type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
		group->generalShader = current_shader_offset;
		group->closestHitShader = VK_SHADER_UNUSED_KHR;
		group->anyHitShader = VK_SHADER_UNUSED_KHR;
		group->intersectionShader = VK_SHADER_UNUSED_KHR;

		current_shader_offset++;
		current_group_offset++;
	}

	for (uint32_t i = 0; i < desc->num_intersection_functions; ++i)
	{
		Vulkan_Shader *closesthit_shader_ptr = NULL;
		Vulkan_Shader *anyhit_shader_ptr = NULL;
		Vulkan_Shader *intersection_shader_ptr = NULL;
		
		closesthit_shader_ptr = opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->intersection_functions[i].closesthit_function.shader);
		anyhit_shader_ptr = opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->intersection_functions[i].anyhit_function.shader);
		intersection_shader_ptr = opal_poolGetElement(&device_ptr->shaders, (Opal_PoolHandle)desc->intersection_functions[i].intersection_function.shader);

		VkRayTracingShaderGroupCreateInfoKHR *group = &shader_groups[current_group_offset];
		group->sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
		group->type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
		group->generalShader = VK_SHADER_UNUSED_KHR;
		group->closestHitShader = VK_SHADER_UNUSED_KHR;
		group->anyHitShader = VK_SHADER_UNUSED_KHR;
		group->intersectionShader = VK_SHADER_UNUSED_KHR;

		if (closesthit_shader_ptr)
		{
			const char *name = desc->intersection_functions[i].closesthit_function.name;
			assert(name);

			VkPipelineShaderStageCreateInfo *stage = &shader_stages[current_shader_offset];
			stage->sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
			stage->stage = VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR;
			stage->module = closesthit_shader_ptr->shader;
			stage->pName = name;

			group->closestHitShader = current_shader_offset++;
		}

		if (anyhit_shader_ptr)
		{
			const char *name = desc->intersection_functions[i].anyhit_function.name;
			assert(name);

			VkPipelineShaderStageCreateInfo *stage = &shader_stages[current_shader_offset];
			stage->sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
			stage->stage = VK_SHADER_STAGE_ANY_HIT_BIT_KHR;
			stage->module = anyhit_shader_ptr->shader;
			stage->pName = name;

			group->anyHitShader = current_shader_offset++;
		}

		if (intersection_shader_ptr)
		{
			const char *name = desc->intersection_functions[i].intersection_function.name;
			assert(name);

			VkPipelineShaderStageCreateInfo *stage = &shader_stages[current_shader_offset];
			stage->sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
			stage->stage = VK_SHADER_STAGE_INTERSECTION_BIT_KHR;
			stage->module = intersection_shader_ptr->shader;
			stage->pName = name;

			group->intersectionShader = current_shader_offset++;
			group->type = VK_RAY_TRACING_SHADER_GROUP_TYPE_PROCEDURAL_HIT_GROUP_KHR;
		}

		current_group_offset++;
	}

	assert(current_shader_offset <= max_shader_modules);
	assert(current_group_offset <= max_shader_groups);

	// pipeline
	VkRayTracingPipelineCreateInfoKHR pipeline_info = {0};
	pipeline_info.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR;
	pipeline_info.flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
	pipeline_info.stageCount = current_shader_offset;
	pipeline_info.pStages = shader_stages;
	pipeline_info.groupCount = current_group_offset;
	pipeline_info.pGroups = shader_groups;
	pipeline_info.maxPipelineRayRecursionDepth = desc->max_recursion_depth;
	pipeline_info.layout = vulkan_pipeline_layout;

	VkResult vulkan_result = device_ptr->vk.vkCreateRayTracingPipelinesKHR(vulkan_device, VK_NULL_HANDLE, vulkan_pipeline_cache, 1, &pipeline_info, NULL, &vulkan_pipeline);

	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	uint32_t handle_size = device_ptr->raytrace_properties.shaderGroupHandleSize;
	uint32_t num_raygen_handles = desc->num_raygen_functions;
	uint32_t num_miss_handles = desc->num_miss_functions;
	uint32_t num_intersection_handles = desc->num_intersection_functions;

	uint32_t num_groups = num_raygen_handles + num_miss_handles + num_intersection_handles;

	void *shader_handles = malloc(handle_size * num_groups);
	vulkan_result = device_ptr->vk.vkGetRayTracingShaderGroupHandlesKHR(vulkan_device, vulkan_pipeline, 0, num_groups, handle_size * num_groups, shader_handles);
	if (vulkan_result != VK_SUCCESS)
	{
		device_ptr->vk.vkDestroyPipeline(device_ptr->device, vulkan_pipeline, NULL);
		free(shader_handles);
		return OPAL_VULKAN_ERROR;
	}

	Vulkan_RaytracePipeline result = {0};
	result.pipeline = vulkan_pipeline;
	result.num_raygen_handles = num_raygen_handles;
	result.num_miss_handles = num_miss_handles;
	result.num_intersection_handles = num_intersection_handles;
	result.shader_handles = shader_handles;

	*pipeline = (Opal_RaytracePipeline)opal_poolAddElement(&device_ptr->raytrace_pipelines, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCreateSwapchain(Opal_Device this, const Opal_SwapchainDesc *desc, Opal_Swapchain *swapchain)
{
	assert(this);
	assert(desc);
	assert(swapchain);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkSwapchainKHR old_swapchain = VK_NULL_HANDLE;
	if (desc->old_swapchain != OPAL_NULL_HANDLE)
	{
		Vulkan_Swapchain *old_swapchain_ptr = (Vulkan_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)desc->old_swapchain);
		assert(old_swapchain_ptr);

		old_swapchain = old_swapchain_ptr->swapchain;
	}

	Vulkan_Swapchain result = {0};
	Opal_Result opal_result = vulkan_buildSwapchain(device_ptr, desc, old_swapchain, &result);

	if (desc->old_swapchain != OPAL_NULL_HANDLE)
		vulkan_deviceDestroySwapchain(this, desc->old_swapchain);

	if (opal_result != OPAL_SUCCESS)
		return opal_result;

	*swapchain = (Opal_Swapchain)opal_poolAddElement(&device_ptr->swapchains, &result);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroySemaphore(Opal_Device this, Opal_Semaphore semaphore)
{
	assert(this);
	assert(semaphore);

	Opal_PoolHandle handle = (Opal_PoolHandle)semaphore;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_Semaphore *semaphore_ptr = (Vulkan_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, handle);
	assert(semaphore_ptr);

	opal_poolRemoveElement(&device_ptr->semaphores, handle);

	vulkan_destroySemaphore(device_ptr, semaphore_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyFence(Opal_Device this, Opal_Fence fence)
{
	assert(this);
	assert(fence);

	Opal_PoolHandle handle = (Opal_PoolHandle)fence;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_Fence *fence_ptr = (Vulkan_Fence *)opal_poolGetElement(&device_ptr->fences, handle);
	assert(fence_ptr);

	opal_poolRemoveElement(&device_ptr->fences, handle);

	vulkan_destroyFence(device_ptr, fence_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyBuffer(Opal_Device this, Opal_Buffer buffer)
{
	assert(this);
	assert(buffer);

	Opal_PoolHandle handle = (Opal_PoolHandle)buffer;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_Buffer *buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, handle);
	assert(buffer_ptr);

	opal_poolRemoveElement(&device_ptr->buffers, handle);

	vulkan_destroyBuffer(device_ptr, buffer_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyTexture(Opal_Device this, Opal_Texture texture)
{
	assert(this);
	assert(texture);

	Opal_PoolHandle handle = (Opal_PoolHandle)texture;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_Image *image_ptr = (Vulkan_Image *)opal_poolGetElement(&device_ptr->images, handle);
	assert(image_ptr);
	assert(image_ptr->swapchain_image == VK_FALSE);

	opal_poolRemoveElement(&device_ptr->images, handle);

	vulkan_destroyTexture(device_ptr, image_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyTextureView(Opal_Device this, Opal_TextureView texture_view)
{
	assert(this);
	assert(texture_view);

	Opal_PoolHandle handle = (Opal_PoolHandle)texture_view;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_ImageView *image_view_ptr = (Vulkan_ImageView *)opal_poolGetElement(&device_ptr->image_views, handle);
	assert(image_view_ptr);
	assert(image_view_ptr->swapchain_image == VK_FALSE);

	opal_poolRemoveElement(&device_ptr->image_views, handle);

	vulkan_destroyTextureView(device_ptr, image_view_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroySampler(Opal_Device this, Opal_Sampler sampler)
{
	assert(this);
	assert(sampler);

	Opal_PoolHandle handle = (Opal_PoolHandle)sampler;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_Sampler *sampler_ptr = (Vulkan_Sampler *)opal_poolGetElement(&device_ptr->samplers, handle);
	assert(sampler_ptr);

	opal_poolRemoveElement(&device_ptr->samplers, handle);

	vulkan_destroySampler(device_ptr, sampler_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyAccelerationStructure(Opal_Device this, Opal_AccelerationStructure acceleration_structure)
{
	assert(this);
	assert(acceleration_structure);

	Opal_PoolHandle handle = (Opal_PoolHandle)acceleration_structure;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_AccelerationStructure *acceleration_structure_ptr = (Vulkan_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, handle);
	assert(acceleration_structure_ptr);

	opal_poolRemoveElement(&device_ptr->acceleration_structures, handle);

	vulkan_destroyAccelerationStructure(device_ptr, acceleration_structure_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyShaderBindingTable(Opal_Device this, Opal_ShaderBindingTable shader_binding_table)
{
	assert(this);
	assert(shader_binding_table);

	Opal_PoolHandle handle = (Opal_PoolHandle)shader_binding_table;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_ShaderBindingTable *shader_binding_table_ptr = (Vulkan_ShaderBindingTable *)opal_poolGetElement(&device_ptr->shader_binding_tables, handle);
	assert(shader_binding_table_ptr);

	opal_poolRemoveElement(&device_ptr->shader_binding_tables, handle);

	vulkan_destroyShaderBindingTable(device_ptr, shader_binding_table_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyCommandAllocator(Opal_Device this, Opal_CommandAllocator command_allocator)
{
	assert(this);
	assert(command_allocator);

	Opal_PoolHandle handle = (Opal_PoolHandle)command_allocator;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_CommandAllocator *command_allocator_ptr = (Vulkan_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, handle);
	assert(command_allocator_ptr);

	// TODO: fix memory leak caused by orphaned Vulkan_CommandBuffer instances

	opal_poolRemoveElement(&device_ptr->command_allocators, handle);

	vulkan_destroyCommandAllocator(device_ptr, command_allocator_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyCommandBuffer(Opal_Device this, Opal_CommandBuffer command_buffer)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	VkDevice vulkan_device = device_ptr->device;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);

	Vulkan_CommandAllocator *command_allocator_ptr = (Vulkan_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, (Opal_PoolHandle)command_buffer_ptr->command_allocator);
	assert(command_allocator_ptr);

	device_ptr->vk.vkFreeCommandBuffers(vulkan_device, command_allocator_ptr->pool, 1, &command_buffer_ptr->command_buffer);

	// TODO: remove handle from Vulkan_CommandAllocator instance

	opal_poolRemoveElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyShader(Opal_Device this, Opal_Shader shader)
{
	assert(this);
	assert(shader);

	Opal_PoolHandle handle = (Opal_PoolHandle)shader;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_Shader *shader_ptr = (Vulkan_Shader *)opal_poolGetElement(&device_ptr->shaders, handle);
	assert(shader_ptr);

	opal_poolRemoveElement(&device_ptr->shaders, handle);

	vulkan_destroyShader(device_ptr, shader_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyDescriptorHeap(Opal_Device this, Opal_DescriptorHeap descriptor_heap)
{
	assert(this);
	assert(descriptor_heap);

	Opal_PoolHandle handle = (Opal_PoolHandle)descriptor_heap;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_DescriptorHeap *descriptor_heap_ptr = (Vulkan_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, handle);
	assert(descriptor_heap_ptr);

	opal_poolRemoveElement(&device_ptr->descriptor_heaps, handle);

	vulkan_destroyDescriptorHeap(device_ptr, descriptor_heap_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyDescriptorSetLayout(Opal_Device this, Opal_DescriptorSetLayout descriptor_set_layout)
{
	assert(this);
	assert(descriptor_set_layout);

	Opal_PoolHandle handle = (Opal_PoolHandle)descriptor_set_layout;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_DescriptorSetLayout *descriptor_set_layout_ptr = (Vulkan_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, handle);
	assert(descriptor_set_layout_ptr);

	opal_poolRemoveElement(&device_ptr->descriptor_set_layouts, handle);

	vulkan_destroyDescriptorSetLayout(device_ptr, descriptor_set_layout_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyPipelineLayout(Opal_Device this, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(pipeline_layout);

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline_layout;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_PipelineLayout *pipeline_layout_ptr = (Vulkan_PipelineLayout *)opal_poolGetElement(&device_ptr->pipeline_layouts, handle);
	assert(pipeline_layout_ptr);

	opal_poolRemoveElement(&device_ptr->pipeline_layouts, handle);

	vulkan_destroyPipelineLayout(device_ptr, pipeline_layout_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyGraphicsPipeline(Opal_Device this, Opal_GraphicsPipeline pipeline)
{
	assert(this);
	assert(pipeline);

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_GraphicsPipeline *pipeline_ptr = (Vulkan_GraphicsPipeline *)opal_poolGetElement(&device_ptr->graphics_pipelines, handle);
	assert(pipeline_ptr);

	opal_poolRemoveElement(&device_ptr->graphics_pipelines, handle);

	vulkan_destroyGraphicsPipeline(device_ptr, pipeline_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyComputePipeline(Opal_Device this, Opal_ComputePipeline pipeline)
{
	assert(this);
	assert(pipeline);

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_ComputePipeline *pipeline_ptr = (Vulkan_ComputePipeline *)opal_poolGetElement(&device_ptr->compute_pipelines, handle);
	assert(pipeline_ptr);

	opal_poolRemoveElement(&device_ptr->compute_pipelines, handle);

	vulkan_destroyComputePipeline(device_ptr, pipeline_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroyRaytracePipeline(Opal_Device this, Opal_RaytracePipeline pipeline)
{
	assert(this);
	assert(pipeline);

	Opal_PoolHandle handle = (Opal_PoolHandle)pipeline;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_RaytracePipeline *pipeline_ptr = (Vulkan_RaytracePipeline *)opal_poolGetElement(&device_ptr->raytrace_pipelines, handle);
	assert(pipeline_ptr);

	opal_poolRemoveElement(&device_ptr->raytrace_pipelines, handle);

	vulkan_destroyRaytracePipeline(device_ptr, pipeline_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroySwapchain(Opal_Device this, Opal_Swapchain swapchain)
{
	assert(this);
	assert(swapchain);

	Opal_PoolHandle handle = (Opal_PoolHandle)swapchain;
	assert(handle != OPAL_POOL_HANDLE_NULL);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_Swapchain *swapchain_ptr = (Vulkan_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, handle);
	assert(swapchain_ptr);

	opal_poolRemoveElement(&device_ptr->swapchains, handle);

	vulkan_destroySwapchain(device_ptr, swapchain_ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceDestroy(Opal_Device this)
{
	assert(this);

	Vulkan_Device *ptr = (Vulkan_Device *)this;

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->swapchains);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_Swapchain *swapchain_ptr = (Vulkan_Swapchain *)opal_poolGetElementByIndex(&ptr->swapchains, head);
			vulkan_destroySwapchain(ptr, swapchain_ptr);

			head = opal_poolGetNextIndex(&ptr->swapchains, head);
		}


		opal_poolShutdown(&ptr->swapchains);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->raytrace_pipelines);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_RaytracePipeline *pipeline_ptr = (Vulkan_RaytracePipeline *)opal_poolGetElementByIndex(&ptr->raytrace_pipelines, head);
			vulkan_destroyRaytracePipeline(ptr, pipeline_ptr);

			head = opal_poolGetNextIndex(&ptr->raytrace_pipelines, head);
		}

		opal_poolShutdown(&ptr->raytrace_pipelines);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->compute_pipelines);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_ComputePipeline *pipeline_ptr = (Vulkan_ComputePipeline *)opal_poolGetElementByIndex(&ptr->compute_pipelines, head);
			vulkan_destroyComputePipeline(ptr, pipeline_ptr);

			head = opal_poolGetNextIndex(&ptr->compute_pipelines, head);
		}

		opal_poolShutdown(&ptr->compute_pipelines);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->graphics_pipelines);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_GraphicsPipeline *pipeline_ptr = (Vulkan_GraphicsPipeline *)opal_poolGetElementByIndex(&ptr->graphics_pipelines, head);
			vulkan_destroyGraphicsPipeline(ptr, pipeline_ptr);

			head = opal_poolGetNextIndex(&ptr->graphics_pipelines, head);
		}

		opal_poolShutdown(&ptr->graphics_pipelines);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->descriptor_sets);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_DescriptorSet *descriptor_set_ptr = (Vulkan_DescriptorSet *)opal_poolGetElementByIndex(&ptr->descriptor_sets, head);
			vulkan_destroyDescriptorSet(ptr, descriptor_set_ptr);

			head = opal_poolGetNextIndex(&ptr->descriptor_sets, head);
		}

		opal_poolShutdown(&ptr->descriptor_sets);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->pipeline_layouts);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_PipelineLayout *pipeline_layout_ptr = (Vulkan_PipelineLayout *)opal_poolGetElementByIndex(&ptr->pipeline_layouts, head);
			vulkan_destroyPipelineLayout(ptr, pipeline_layout_ptr);

			head = opal_poolGetNextIndex(&ptr->pipeline_layouts, head);
		}

		opal_poolShutdown(&ptr->pipeline_layouts);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->descriptor_set_layouts);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_DescriptorSetLayout *descriptor_set_layout_ptr = (Vulkan_DescriptorSetLayout *)opal_poolGetElementByIndex(&ptr->descriptor_set_layouts, head);
			vulkan_destroyDescriptorSetLayout(ptr, descriptor_set_layout_ptr);

			head = opal_poolGetNextIndex(&ptr->descriptor_set_layouts, head);
		}

		opal_poolShutdown(&ptr->descriptor_set_layouts);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->descriptor_heaps);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_DescriptorHeap *descriptor_heap_ptr = (Vulkan_DescriptorHeap *)opal_poolGetElementByIndex(&ptr->descriptor_heaps, head);
			vulkan_destroyDescriptorHeap(ptr, descriptor_heap_ptr);

			head = opal_poolGetNextIndex(&ptr->descriptor_heaps, head);
		}

		opal_poolShutdown(&ptr->descriptor_heaps);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->shaders);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_Shader *shader_ptr = (Vulkan_Shader *)opal_poolGetElementByIndex(&ptr->shaders, head);
			vulkan_destroyShader(ptr, shader_ptr);

			head = opal_poolGetNextIndex(&ptr->shaders, head);
		}

		opal_poolShutdown(&ptr->shaders);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->command_allocators);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_CommandAllocator *command_allocator_ptr = (Vulkan_CommandAllocator *)opal_poolGetElementByIndex(&ptr->command_allocators, head);
			vulkan_destroyCommandAllocator(ptr, command_allocator_ptr);

			head = opal_poolGetNextIndex(&ptr->command_allocators, head);
		}

		opal_poolShutdown(&ptr->command_allocators);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->shader_binding_tables);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_ShaderBindingTable *shader_binding_table_ptr = (Vulkan_ShaderBindingTable *)opal_poolGetElementByIndex(&ptr->shader_binding_tables, head);
			vulkan_destroyShaderBindingTable(ptr, shader_binding_table_ptr);

			head = opal_poolGetNextIndex(&ptr->shader_binding_tables, head);
		}

		opal_poolShutdown(&ptr->shader_binding_tables);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->acceleration_structures);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_AccelerationStructure *acceleration_structure_ptr = (Vulkan_AccelerationStructure *)opal_poolGetElementByIndex(&ptr->acceleration_structures, head);
			vulkan_destroyAccelerationStructure(ptr, acceleration_structure_ptr);

			head = opal_poolGetNextIndex(&ptr->acceleration_structures, head);
		}

		opal_poolShutdown(&ptr->acceleration_structures);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->samplers);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_Sampler *sampler_ptr = (Vulkan_Sampler *)opal_poolGetElementByIndex(&ptr->samplers, head);
			vulkan_destroySampler(ptr, sampler_ptr);

			head = opal_poolGetNextIndex(&ptr->samplers, head);
		}

		opal_poolShutdown(&ptr->samplers);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->image_views);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_ImageView *image_view_ptr = (Vulkan_ImageView *)opal_poolGetElementByIndex(&ptr->image_views, head);
			vulkan_destroyTextureView(ptr, image_view_ptr);

			head = opal_poolGetNextIndex(&ptr->image_views, head);
		}

		opal_poolShutdown(&ptr->image_views);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->images);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_Image *image_ptr = (Vulkan_Image *)opal_poolGetElementByIndex(&ptr->images, head);
			vulkan_destroyTexture(ptr, image_ptr);

			head = opal_poolGetNextIndex(&ptr->images, head);
		}

		opal_poolShutdown(&ptr->images);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->buffers);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_Buffer *buffer_ptr = (Vulkan_Buffer *)opal_poolGetElementByIndex(&ptr->buffers, head);
			vulkan_destroyBuffer(ptr, buffer_ptr);

			head = opal_poolGetNextIndex(&ptr->buffers, head);
		}

		opal_poolShutdown(&ptr->buffers);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->fences);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_Fence *fence_ptr = (Vulkan_Fence *)opal_poolGetElementByIndex(&ptr->fences, head);
			vulkan_destroyFence(ptr, fence_ptr);

			head = opal_poolGetNextIndex(&ptr->fences, head);
		}

		opal_poolShutdown(&ptr->fences);
	}

	{
		uint32_t head = opal_poolGetHeadIndex(&ptr->semaphores);
		while (head != OPAL_POOL_HANDLE_NULL)
		{
			Vulkan_Semaphore *semaphore_ptr = (Vulkan_Semaphore *)opal_poolGetElementByIndex(&ptr->semaphores, head);
			vulkan_destroySemaphore(ptr, semaphore_ptr);

			head = opal_poolGetNextIndex(&ptr->semaphores, head);
		}

		opal_poolShutdown(&ptr->semaphores);
	}

	for (uint32_t i = 0; i < OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX; ++i)
		free(ptr->queue_handles[i]);

	opal_poolShutdown(&ptr->queues);
	opal_poolShutdown(&ptr->command_buffers);

	opal_bumpShutdown(&ptr->bump);

#ifdef OPAL_HAS_VMA
	if (ptr->use_vma > 0)
	{
		vmaDestroyAllocator(ptr->vma_allocator);
	}
	else
#endif
	{
		Opal_Result result = vulkan_allocatorShutdown(ptr);
		assert(result == OPAL_SUCCESS);

		OPAL_UNUSED(result);
	}

	vkDestroyDevice(ptr->device, NULL);

	free(ptr);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceBuildShaderBindingTable(Opal_Device this, Opal_ShaderBindingTable shader_binding_table, const Opal_ShaderBindingTableBuildDesc *desc)
{
	assert(this);
	assert(shader_binding_table);
	assert(desc);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	uint32_t handle_size = device_ptr->raytrace_properties.shaderGroupHandleSize;
	uint32_t handle_alignment = device_ptr->raytrace_properties.shaderGroupHandleAlignment;
	uint32_t base_alignment = device_ptr->raytrace_properties.shaderGroupBaseAlignment;

	uint32_t aligned_handle_size = alignUp(handle_size, handle_alignment);

	Vulkan_ShaderBindingTable *shader_binding_table_ptr = (Vulkan_ShaderBindingTable *)opal_poolGetElement(&device_ptr->shader_binding_tables, (Opal_PoolHandle)shader_binding_table);
	assert(shader_binding_table_ptr);

	Vulkan_RaytracePipeline *pipeline_ptr = (Vulkan_RaytracePipeline *)opal_poolGetElement(&device_ptr->raytrace_pipelines, (Opal_PoolHandle)shader_binding_table_ptr->pipeline);
	assert(pipeline_ptr);

	uint64_t sbt_raygen_size = alignUp(desc->num_raygen_indices * aligned_handle_size, base_alignment);
	uint64_t sbt_miss_size = alignUp(desc->num_miss_indices * aligned_handle_size, base_alignment);
	uint64_t sbt_intersection_size = alignUp(desc->num_intersection_indices * aligned_handle_size, base_alignment);

	uint64_t sbt_buffer_size = sbt_raygen_size + sbt_miss_size + sbt_intersection_size;

	if (shader_binding_table_ptr->buffer_size < sbt_buffer_size)
	{
		if (shader_binding_table_ptr->buffer != VK_NULL_HANDLE)
		{
#if OPAL_HAS_VMA
			if (device_ptr->use_vma)
			{
				vmaUnmapMemory(device_ptr->vma_allocator, shader_binding_table_ptr->vma_allocation);
				vmaDestroyBuffer(device_ptr->vma_allocator, shader_binding_table_ptr->buffer, shader_binding_table_ptr->vma_allocation);
			}
			else
#endif
			{
				device_ptr->vk.vkDestroyBuffer(device_ptr->device, shader_binding_table_ptr->buffer, NULL);
				vulkan_allocatorUnmapMemory(device_ptr, shader_binding_table_ptr->allocation);
				vulkan_allocatorFreeMemory(device_ptr, shader_binding_table_ptr->allocation);
			}

			shader_binding_table_ptr->buffer = VK_NULL_HANDLE;
			shader_binding_table_ptr->buffer_ptr = NULL;
		}

		VkBufferCreateInfo buffer_info = {0};
		buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		buffer_info.size = sbt_buffer_size;
		buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		buffer_info.usage = VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT_KHR;

#ifdef OPAL_HAS_VMA
		if (device_ptr->use_vma > 0)
		{
			VmaAllocationCreateInfo allocation_info = {0};
			allocation_info.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

			VkResult result = vmaCreateBuffer(device_ptr->vma_allocator, &buffer_info, &allocation_info, &shader_binding_table_ptr->buffer, &shader_binding_table_ptr->vma_allocation, NULL);
			if (result != VK_SUCCESS)
				return OPAL_VULKAN_ERROR;

			result = vmaMapMemory(device_ptr->vma_allocator, shader_binding_table_ptr->vma_allocation, &shader_binding_table_ptr->buffer_ptr);

			if (result != VK_SUCCESS)
			{
				vmaDestroyBuffer(device_ptr->vma_allocator, shader_binding_table_ptr->buffer, shader_binding_table_ptr->vma_allocation);

				shader_binding_table_ptr->buffer = NULL;
				return OPAL_VULKAN_ERROR;
			}
		}
		else
#endif
		{
			Opal_Result result = vulkan_createBuffer(device_ptr, &buffer_info, OPAL_ALLOCATION_MEMORY_TYPE_UPLOAD, OPAL_ALLOCATION_HINT_AUTO, &shader_binding_table_ptr->buffer, &shader_binding_table_ptr->allocation);
			if (result != OPAL_SUCCESS)
				return result;

			result = vulkan_allocatorMapMemory(device_ptr, shader_binding_table_ptr->allocation, &shader_binding_table_ptr->buffer_ptr);

			if (result != OPAL_SUCCESS)
			{
				device_ptr->vk.vkDestroyBuffer(device_ptr->device, shader_binding_table_ptr->buffer, NULL);
				vulkan_allocatorFreeMemory(device_ptr, shader_binding_table_ptr->allocation);

				shader_binding_table_ptr->buffer = NULL;
				return result;
			}
		}

		VkBufferDeviceAddressInfoKHR buffer_address_info = {0};
		buffer_address_info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO_KHR;
		buffer_address_info.buffer = shader_binding_table_ptr->buffer;

		shader_binding_table_ptr->device_address = device_ptr->vk.vkGetBufferDeviceAddressKHR(vulkan_device, &buffer_address_info);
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
	shader_binding_table_ptr->intersection_entry = 0;
	shader_binding_table_ptr->miss_entry = 0;

	if (desc->num_raygen_indices > 0)
		shader_binding_table_ptr->raygen_entry = shader_binding_table_ptr->device_address;

	if (desc->num_miss_indices > 0)
		shader_binding_table_ptr->miss_entry = shader_binding_table_ptr->device_address + sbt_raygen_size;

	if (desc->num_intersection_indices > 0)
		shader_binding_table_ptr->intersection_entry = shader_binding_table_ptr->device_address + sbt_raygen_size + sbt_miss_size;

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceBuildAccelerationStructureInstanceBuffer(Opal_Device this, const Opal_AccelerationStructureInstanceBufferBuildDesc *desc)
{
	assert(this);
	assert(desc);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	uint8_t *dst_data;
	Opal_Result result = vulkan_deviceMapBuffer(this, desc->buffer.buffer, &dst_data);
	if (result != OPAL_SUCCESS)
		return result;

	dst_data += desc->buffer.offset;

	for (uint32_t i = 0; i < desc->num_instances; ++i)
	{
		const Opal_AccelerationStructureInstance *opal_instance = &desc->instances[i];
		VkAccelerationStructureInstanceKHR *vulkan_instance = (VkAccelerationStructureInstanceKHR *)dst_data;

		Vulkan_AccelerationStructure *blas_ptr = (Vulkan_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)opal_instance->blas);
		assert(blas_ptr);

		memcpy(&vulkan_instance->transform, opal_instance->transform, sizeof(VkTransformMatrixKHR));
		vulkan_instance->instanceCustomIndex = opal_instance->custom_index;
		vulkan_instance->mask = opal_instance->mask;
		vulkan_instance->instanceShaderBindingTableRecordOffset = opal_instance->intersection_index_offset;
		vulkan_instance->flags = vulkan_helperToAccelerationStructureGeometryInstanceFlags(opal_instance->flags);
		vulkan_instance->accelerationStructureReference = blas_ptr->device_address;

		dst_data += sizeof(VkAccelerationStructureInstanceKHR);
	}

	return vulkan_deviceUnmapBuffer(this, desc->buffer.buffer);
}

static Opal_Result vulkan_deviceResetCommandAllocator(Opal_Device this, Opal_CommandAllocator command_allocator)
{
	assert(this);
	assert(command_allocator);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	Vulkan_CommandAllocator *command_allocator_ptr = (Vulkan_CommandAllocator *)opal_poolGetElement(&device_ptr->command_allocators, (Opal_PoolHandle)command_allocator);
	assert(command_allocator_ptr);

	VkResult vulkan_result = device_ptr->vk.vkResetCommandPool(vulkan_device, command_allocator_ptr->pool, 0);
	if (vulkan_result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceAllocateDescriptorSet(Opal_Device this, const Opal_DescriptorSetAllocationDesc *desc, Opal_DescriptorSet *descriptor_set)
{
	assert(this);
	assert(desc);
	assert(descriptor_set);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDescriptorSet vulkan_descriptor_set = VK_NULL_HANDLE;

	Vulkan_DescriptorSetLayout *descriptor_set_layout_ptr = (Vulkan_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)desc->layout);
	assert(descriptor_set_layout_ptr);

	Vulkan_DescriptorSet result = {0};
	result.allocation.metadata = OPAL_NODE_INDEX_NULL;

	uint32_t dynamic = (descriptor_set_layout_ptr->flags & OPAL_DESCRIPTOR_SET_LAYOUT_CREATION_FLAGS_DYNAMIC) != 0;

	if (dynamic)
	{
		assert(desc->num_entries <= descriptor_set_layout_ptr->num_entries);

		result.dynamic_entries = (Opal_DescriptorSetEntry *)malloc(sizeof(Opal_DescriptorSetEntry) * descriptor_set_layout_ptr->num_entries);
		memset(result.dynamic_entries, 0, sizeof(Opal_DescriptorSetEntry) * descriptor_set_layout_ptr->num_entries);
	}
	else
	{
		Vulkan_DescriptorHeap *descriptor_heap_ptr = (Vulkan_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)desc->heap);
		assert(descriptor_heap_ptr);

		Opal_Result opal_result = opal_heapAlloc(&descriptor_heap_ptr->heap, descriptor_set_layout_ptr->num_blocks, &result.allocation);
		if (opal_result != OPAL_SUCCESS)
			return opal_result;
	}

	result.set = vulkan_descriptor_set;
	result.layout = desc->layout;
	result.heap = desc->heap;

	*descriptor_set = (Opal_DescriptorSet)opal_poolAddElement(&device_ptr->descriptor_sets, &result);

	if (desc->num_entries == 0)
		return OPAL_SUCCESS;

	assert(desc->entries);

	Opal_Result opal_result = vulkan_deviceUpdateDescriptorSet(this, *descriptor_set, desc->num_entries, desc->entries);
	if (opal_result != OPAL_SUCCESS)
	{
		vulkan_deviceFreeDescriptorSet(this, *descriptor_set);
		*descriptor_set = OPAL_NULL_HANDLE;
	}

	return opal_result;
}

static Opal_Result vulkan_deviceFreeDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(descriptor_set);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_DescriptorSet *descriptor_set_ptr = (Vulkan_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	vulkan_destroyDescriptorSet(device_ptr, descriptor_set_ptr);

	opal_poolRemoveElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceMapBuffer(Opal_Device this, Opal_Buffer buffer, void **ptr)
{
	assert(this);
	assert(buffer);
	assert(ptr);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	Vulkan_Buffer *buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer);
	assert(buffer_ptr);

#if OPAL_HAS_VMA
	if (device_ptr->use_vma > 0)
	{
		VkResult result = vmaMapMemory(device_ptr->vma_allocator, buffer_ptr->vma_allocation, ptr);

		if (result != VK_SUCCESS)
			return OPAL_VULKAN_ERROR;
	}
	else
#endif
	{
		Opal_Result result = vulkan_allocatorMapMemory(device_ptr, buffer_ptr->allocation, ptr);

		if (result != OPAL_SUCCESS)
			return result;
	}

	buffer_ptr->map_count++;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceUnmapBuffer(Opal_Device this, Opal_Buffer buffer)
{
	assert(this);
	assert(buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	Vulkan_Buffer *buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)buffer);
	assert(buffer_ptr);
	assert(buffer_ptr->map_count > 0);

#if OPAL_HAS_VMA
	if (device_ptr->use_vma > 0)
	{
		vmaUnmapMemory(device_ptr->vma_allocator, buffer_ptr->vma_allocation);
	}
	else
#endif
	{
		vulkan_allocatorUnmapMemory(device_ptr, buffer_ptr->allocation);
	}

	buffer_ptr->map_count--;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceWriteBuffer(Opal_Device this, Opal_Buffer buffer, uint64_t offset, const void *data, uint64_t size)
{
	assert(this);
	assert(buffer);
	assert(data);
	assert(size > 0);

	uint8_t *ptr = NULL;
	Opal_Result result = vulkan_deviceMapBuffer(this, buffer, &ptr);
	if (result != OPAL_SUCCESS)
		return result;

	memcpy(ptr + offset, data, size);

	return vulkan_deviceUnmapBuffer(this, buffer);
}

static Opal_Result vulkan_deviceUpdateDescriptorSet(Opal_Device this, Opal_DescriptorSet descriptor_set, uint32_t num_entries, const Opal_DescriptorSetEntry *entries)
{
	assert(this);
	assert(descriptor_set);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	Vulkan_DescriptorSet *descriptor_set_ptr = (Vulkan_DescriptorSet *)opal_poolGetElement(&device_ptr->descriptor_sets, (Opal_PoolHandle)descriptor_set);
	assert(descriptor_set_ptr);

	Vulkan_DescriptorSetLayout *descriptor_set_layout_ptr = (Vulkan_DescriptorSetLayout *)opal_poolGetElement(&device_ptr->descriptor_set_layouts, (Opal_PoolHandle)descriptor_set_ptr->layout);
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
		for (uint32_t j = 0; j < descriptor_set_layout_ptr->num_entries; ++j)
		{
			const VkDescriptorSetLayoutBinding *info = &descriptor_set_layout_ptr->entries[j];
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

	Vulkan_DescriptorHeap *descriptor_heap_ptr = (Vulkan_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)descriptor_set_ptr->heap);
	assert(descriptor_heap_ptr);

	uint8_t *base_ptr = descriptor_heap_ptr->buffer_ptr + descriptor_set_ptr->allocation.offset * device_ptr->descriptor_buffer_properties.descriptorBufferOffsetAlignment;

	for (uint32_t i = 0; i < num_indices; ++i)
	{
		uint32_t layout_index = layout_indices[i].layout;
		uint32_t entry_index = layout_indices[i].entry;

		const VkDescriptorSetLayoutBinding *info = &descriptor_set_layout_ptr->entries[layout_index];
		assert(info->descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC);
		assert(info->descriptorType != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC);

		const Opal_DescriptorSetEntry *entry = &entries[entry_index];
		assert(info->binding == entry->binding);

		uint8_t *descriptor_ptr = base_ptr + descriptor_set_layout_ptr->offsets[layout_index];

		VkDescriptorImageInfo image_info = {0};

		VkDescriptorAddressInfoEXT address_info = {0};
		address_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT;

		VkDescriptorGetInfoEXT descriptor_info = {0};
		descriptor_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT;
		descriptor_info.type = info->descriptorType;
		size_t descriptor_size = 0;

		switch (info->descriptorType)
		{
			case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
			{
				Opal_TextureView data = entry->data.texture_view;

				Vulkan_ImageView *image_view_ptr = (Vulkan_ImageView *)opal_poolGetElement(&device_ptr->image_views, (Opal_PoolHandle)data);
				assert(image_view_ptr);
				assert(popcnt(image_view_ptr->aspect_mask) == 1);

				image_info.imageView = image_view_ptr->image_view;
				image_info.sampler = NULL;
				image_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

				descriptor_info.data.pSampledImage = &image_info;
				descriptor_size = device_ptr->descriptor_buffer_properties.sampledImageDescriptorSize;
			}
			break;

			case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
			{
				Opal_TextureView data = entry->data.texture_view;

				Vulkan_ImageView *image_view_ptr = (Vulkan_ImageView *)opal_poolGetElement(&device_ptr->image_views, (Opal_PoolHandle)data);
				assert(image_view_ptr);
				assert(popcnt(image_view_ptr->aspect_mask) == 1);

				image_info.imageView = image_view_ptr->image_view;
				image_info.sampler = NULL;
				image_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

				descriptor_info.data.pStorageImage = &image_info;
				descriptor_size = device_ptr->descriptor_buffer_properties.storageImageDescriptorSize;
			}
			break;

			case VK_DESCRIPTOR_TYPE_SAMPLER:
			{
				Opal_Sampler data = entry->data.sampler;

				Vulkan_Sampler *sampler_ptr = (Vulkan_Sampler *)opal_poolGetElement(&device_ptr->samplers, (Opal_PoolHandle)data);
				assert(sampler_ptr);

				descriptor_info.data.pSampler = &sampler_ptr->sampler;
				descriptor_size = device_ptr->descriptor_buffer_properties.samplerDescriptorSize;
			}
			break;

			case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
			{
				Opal_StorageBufferView data = entry->data.storage_buffer_view;

				Vulkan_Buffer *buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)data.buffer);
				assert(buffer_ptr);

				address_info.address = buffer_ptr->device_address + data.offset;
				address_info.range = data.element_size * data.num_elements;
				address_info.format = VK_FORMAT_UNDEFINED;

				descriptor_info.data.pStorageBuffer = &address_info;
				descriptor_size = device_ptr->descriptor_buffer_properties.storageBufferDescriptorSize;
			}
			break;

			case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
			{
				Opal_BufferView data = entry->data.buffer_view;

				Vulkan_Buffer *buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)data.buffer);
				assert(buffer_ptr);

				address_info.address = buffer_ptr->device_address + data.offset;
				address_info.range = data.size;
				address_info.format = VK_FORMAT_UNDEFINED;

				descriptor_info.data.pUniformBuffer = &address_info;
				descriptor_size = device_ptr->descriptor_buffer_properties.uniformBufferDescriptorSize;
			}
			break;

			case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
			{
				Opal_AccelerationStructure data = entry->data.acceleration_structure;

				Vulkan_AccelerationStructure *acceleration_structure_ptr = (Vulkan_AccelerationStructure *)opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)data);
				assert(acceleration_structure_ptr);

				descriptor_info.data.accelerationStructure = acceleration_structure_ptr->device_address;
				descriptor_size = device_ptr->descriptor_buffer_properties.accelerationStructureDescriptorSize;
			}
			break;
		}

		assert(descriptor_size > 0);
		device_ptr->vk.vkGetDescriptorEXT(vulkan_device, &descriptor_info, descriptor_size, descriptor_ptr);
	}

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceBeginCommandBuffer(Opal_Device this, Opal_CommandBuffer command_buffer)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);

	VkCommandBufferBeginInfo info = {0};
	info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

	VkResult result = device_ptr->vk.vkBeginCommandBuffer(command_buffer_ptr->command_buffer, &info);
	if (result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	command_buffer_ptr->pipeline_layout = OPAL_NULL_HANDLE;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceEndCommandBuffer(Opal_Device this, Opal_CommandBuffer command_buffer)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);

	VkResult result = device_ptr->vk.vkEndCommandBuffer(command_buffer_ptr->command_buffer);
	if (result != VK_SUCCESS)
		return OPAL_VULKAN_ERROR;

	command_buffer_ptr->pipeline_layout = OPAL_NULL_HANDLE;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceQuerySemaphore(Opal_Device this, Opal_Semaphore semaphore, uint64_t *value)
{
	assert(this);
	assert(semaphore);
	assert(value);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	Vulkan_Semaphore *semaphore_ptr = (Vulkan_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)semaphore);
	assert(semaphore_ptr);

	VkResult result = device_ptr->vk.vkGetSemaphoreCounterValueKHR(device_ptr->device, semaphore_ptr->semaphore, value);
	return vulkan_checkResult(device_ptr, result);
}

static Opal_Result vulkan_deviceSignalSemaphore(Opal_Device this, Opal_Semaphore semaphore, uint64_t value)
{
	assert(this);
	assert(semaphore);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	Vulkan_Semaphore *semaphore_ptr = (Vulkan_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)semaphore);
	assert(semaphore_ptr);

	VkSemaphoreSignalInfoKHR signal_info = {0};
	signal_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO_KHR;
	signal_info.semaphore = semaphore_ptr->semaphore;
	signal_info.value = value;

	VkResult result = device_ptr->vk.vkSignalSemaphoreKHR(device_ptr->device, &signal_info);
	return vulkan_checkResult(device_ptr, result);
}

static Opal_Result vulkan_deviceWaitSemaphore(Opal_Device this, Opal_Semaphore semaphore, uint64_t value, uint64_t timeout_milliseconds)
{
	assert(this);
	assert(semaphore);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	Vulkan_Semaphore *semaphore_ptr = (Vulkan_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)semaphore);
	assert(semaphore_ptr);

	VkSemaphoreWaitInfoKHR wait_info = {0};
	wait_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO_KHR;
	wait_info.semaphoreCount = 1;
	wait_info.pSemaphores = &semaphore_ptr->semaphore;
	wait_info.pValues = &value;

	VkResult result = device_ptr->vk.vkWaitSemaphoresKHR(device_ptr->device, &wait_info, timeout_milliseconds * 1000000);
	return vulkan_checkResult(device_ptr, result);
}

static Opal_Result vulkan_deviceWaitQueue(Opal_Device this, Opal_Queue queue)
{
	assert(this);
	assert(queue);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_Queue *queue_ptr = (Vulkan_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)queue);
	assert(queue_ptr);

	VkResult result = device_ptr->vk.vkQueueWaitIdle(queue_ptr->queue);
	return vulkan_checkResult(device_ptr, result);
}

static Opal_Result vulkan_deviceWaitIdle(Opal_Device this)
{
	assert(this);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	VkDevice vulkan_device = device_ptr->device;

	VkResult result = device_ptr->vk.vkDeviceWaitIdle(vulkan_device);
	return vulkan_checkResult(device_ptr, result);
}

static Opal_Result vulkan_deviceSubmit(Opal_Device this, Opal_Queue queue, const Opal_SubmitDesc *desc)
{
	assert(this);
	assert(desc);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	assert(desc->num_command_buffers > 0);
	assert(desc->command_buffers);

	Vulkan_Queue *queue_ptr = (Vulkan_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)queue);
	assert(queue_ptr);

	uint32_t wait_semaphores_offset = 0;
	uint32_t wait_masks_offset = 0;
	uint32_t wait_values_offset = 0;
	uint32_t submit_command_buffers_offset = 0;
	uint32_t signal_semaphores_offset = 0;
	uint32_t signal_values_offset = 0;

	opal_bumpReset(&device_ptr->bump);

	uint32_t num_wait_objects = desc->num_wait_semaphores + desc->num_wait_swapchains;
	if (num_wait_objects > 0)
	{
		wait_semaphores_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkSemaphore) * num_wait_objects);
		wait_values_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(uint64_t) * num_wait_objects);
		wait_masks_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkPipelineStageFlags) * num_wait_objects);
	}

	if (desc->num_command_buffers > 0)
		submit_command_buffers_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkCommandBuffer) * desc->num_command_buffers);

	uint32_t num_signal_objects = desc->num_signal_semaphores + desc->num_signal_swapchains;
	if (num_signal_objects > 0)
	{
		signal_semaphores_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkSemaphore) * num_signal_objects);
		signal_values_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(uint64_t) * num_signal_objects);
	}

	VkSemaphore *wait_semaphores = (VkSemaphore *)(device_ptr->bump.data + wait_semaphores_offset);
	uint64_t *wait_values = (uint64_t *)(device_ptr->bump.data + wait_values_offset);
	VkPipelineStageFlags *wait_masks = (VkPipelineStageFlags *)(device_ptr->bump.data + wait_masks_offset);
	VkCommandBuffer *submit_command_buffers = (VkCommandBuffer *)(device_ptr->bump.data + submit_command_buffers_offset);
	VkSemaphore *signal_semaphores = (VkSemaphore *)(device_ptr->bump.data + signal_semaphores_offset);
	uint64_t *signal_values = (uint64_t *)(device_ptr->bump.data + signal_values_offset);

	uint32_t current_wait_object = 0;
	for (uint32_t i = 0; i < desc->num_wait_semaphores; ++i)
	{
		Vulkan_Semaphore *semaphore_ptr = (Vulkan_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)desc->wait_semaphores[i]);
		assert(semaphore_ptr);

		wait_semaphores[current_wait_object] = semaphore_ptr->semaphore;
		wait_values[current_wait_object] = desc->wait_values[i];
		wait_masks[current_wait_object] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

		current_wait_object++;
	}

	for (uint32_t i = 0; i < desc->num_wait_swapchains; ++i)
	{
		Vulkan_Swapchain *swapchain_ptr = (Vulkan_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)desc->wait_swapchains[i]);
		assert(swapchain_ptr);

		wait_semaphores[current_wait_object] = swapchain_ptr->acquire_semaphores[swapchain_ptr->current_semaphore];
		wait_values[current_wait_object] = 0;
		wait_masks[current_wait_object] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		current_wait_object++;
	}

	for (uint32_t i = 0; i < desc->num_command_buffers; ++i)
	{
		Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)desc->command_buffers[i]);
		assert(command_buffer_ptr);

		submit_command_buffers[i] = command_buffer_ptr->command_buffer;
	}

	uint32_t current_signal_object = 0;
	for (uint32_t i = 0; i < desc->num_signal_semaphores; ++i)
	{
		Vulkan_Semaphore *semaphore_ptr = (Vulkan_Semaphore *)opal_poolGetElement(&device_ptr->semaphores, (Opal_PoolHandle)desc->signal_semaphores[i]);
		assert(semaphore_ptr);

		signal_semaphores[current_signal_object] = semaphore_ptr->semaphore;
		signal_values[current_signal_object] = desc->signal_values[i];
		current_signal_object++;
	}

	for (uint32_t i = 0; i < desc->num_signal_swapchains; ++i)
	{
		Vulkan_Swapchain *swapchain_ptr = (Vulkan_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)desc->signal_swapchains[i]);
		assert(swapchain_ptr);

		signal_semaphores[current_signal_object] = swapchain_ptr->present_semaphores[swapchain_ptr->current_image];
		signal_values[current_signal_object] = 0;
		current_signal_object++;
	}

	VkTimelineSemaphoreSubmitInfo timeline_submit_info = {0};
	timeline_submit_info.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR;
	timeline_submit_info.waitSemaphoreValueCount = num_wait_objects;
	timeline_submit_info.pWaitSemaphoreValues = wait_values;
	timeline_submit_info.signalSemaphoreValueCount = num_signal_objects;
	timeline_submit_info.pSignalSemaphoreValues = signal_values;

	VkSubmitInfo submit_info = {0};
	submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submit_info.pNext = &timeline_submit_info;
	submit_info.waitSemaphoreCount = num_wait_objects;
	submit_info.pWaitSemaphores = wait_semaphores;
	submit_info.pWaitDstStageMask = wait_masks;
	submit_info.commandBufferCount = desc->num_command_buffers;
	submit_info.pCommandBuffers = submit_command_buffers;
	submit_info.signalSemaphoreCount = num_signal_objects;
	submit_info.pSignalSemaphores = signal_semaphores;

	VkResult result = device_ptr->vk.vkQueueSubmit(queue_ptr->queue, 1, &submit_info, VK_NULL_HANDLE);
	return vulkan_checkResult(device_ptr, result);
}

static Opal_Result vulkan_deviceAcquire(Opal_Device this, Opal_Swapchain swapchain, Opal_Texture *texture, Opal_TextureView *texture_view)
{
	assert(this);
 	assert(swapchain);
	assert(texture);
	assert(texture_view);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	VkDevice vulkan_device = device_ptr->device;

	Vulkan_Swapchain *swapchain_ptr = (Vulkan_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)swapchain);
	assert(swapchain_ptr);

	uint32_t semaphore_index = swapchain_ptr->current_semaphore + 1;
	semaphore_index %= swapchain_ptr->num_images;

	VkSemaphore vulkan_semaphore = swapchain_ptr->acquire_semaphores[semaphore_index];
	uint64_t timeout = 1000000000ull;

	VkResult result = device_ptr->vk.vkAcquireNextImageKHR(vulkan_device, swapchain_ptr->swapchain, timeout, vulkan_semaphore, VK_NULL_HANDLE, &swapchain_ptr->current_image);
	Opal_Result opal_result = vulkan_checkResult(device_ptr, result);
	if (opal_result != OPAL_SUCCESS)
		return opal_result;

	assert(swapchain_ptr->current_image < swapchain_ptr->num_images);
	*texture = swapchain_ptr->textures[swapchain_ptr->current_image];
	*texture_view = swapchain_ptr->texture_views[swapchain_ptr->current_image];

	swapchain_ptr->current_semaphore = semaphore_index;

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_devicePresent(Opal_Device this, Opal_Swapchain swapchain)
{
	assert(this);
 	assert(swapchain);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;
	if (device_ptr->lost)
		return OPAL_DEVICE_LOST;

	Vulkan_Swapchain *swapchain_ptr = (Vulkan_Swapchain *)opal_poolGetElement(&device_ptr->swapchains, (Opal_PoolHandle)swapchain);
	assert(swapchain_ptr);

	Vulkan_Queue *queue_ptr = (Vulkan_Queue *)opal_poolGetElement(&device_ptr->queues, (Opal_PoolHandle)swapchain_ptr->present_queue);
	assert(queue_ptr);

	VkSemaphore vulkan_semaphore = swapchain_ptr->present_semaphores[swapchain_ptr->current_image];

	VkPresentInfoKHR present_info = {0};
	present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	present_info.swapchainCount = 1;
	present_info.waitSemaphoreCount = 1;
	present_info.pWaitSemaphores = &vulkan_semaphore;
	present_info.pSwapchains = &swapchain_ptr->swapchain;
	present_info.pImageIndices = &swapchain_ptr->current_image;

	VkResult result = device_ptr->vk.vkQueuePresentKHR(queue_ptr->queue, &present_info);
	return vulkan_checkResult(device_ptr, result);
}

static Opal_Result vulkan_deviceCmdSetDescriptorHeap(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorHeap descriptor_heap)
{
	assert(this);
	assert(command_buffer);
	assert(descriptor_heap);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);

	Vulkan_DescriptorHeap *descriptor_heap_ptr = (Vulkan_DescriptorHeap *)opal_poolGetElement(&device_ptr->descriptor_heaps, (Opal_PoolHandle)descriptor_heap);
	assert(descriptor_heap_ptr);

	VkDescriptorBufferBindingInfoEXT info = {0};
	info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT;
	info.address = descriptor_heap_ptr->device_address;
	info.usage = descriptor_heap_ptr->usage;

	device_ptr->vk.vkCmdBindDescriptorBuffersEXT(command_buffer_ptr->command_buffer, 1, &info);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdBeginGraphicsPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_FramebufferDesc *framebuffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);
	assert(framebuffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_NONE);

	if (barriers != NULL)
		vulkan_cmdPipelineBarrier(device_ptr, command_buffer_ptr, barriers);

	VkRenderingAttachmentInfo *vulkan_color_attachments = NULL;
	VkRenderingAttachmentInfo *vulkan_depth_stencil_attachment = NULL;

	uint32_t width = 0;
	uint32_t height = 0;
	VkImageAspectFlags depth_stencil_aspect_mask = 0;

	opal_bumpReset(&device_ptr->bump);

	uint32_t color_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkRenderingAttachmentInfo) * framebuffer->num_color_attachments);
	uint32_t depth_stencil_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkRenderingAttachmentInfo));

	if (framebuffer->num_color_attachments > 0)
	{
		vulkan_color_attachments = (VkRenderingAttachmentInfo *)(device_ptr->bump.data + color_offset);
		memset(vulkan_color_attachments, 0, sizeof(VkRenderingAttachmentInfo) * framebuffer->num_color_attachments);

		for (uint32_t i = 0; i < framebuffer->num_color_attachments; ++i)
		{
			const Opal_FramebufferAttachment *opal_attachment = &framebuffer->color_attachments[i];
			VkRenderingAttachmentInfo *attachment = &vulkan_color_attachments[i];

			Vulkan_ImageView *image_view_ptr = (Vulkan_ImageView *)opal_poolGetElement(&device_ptr->image_views, (Opal_PoolHandle)opal_attachment->texture_view);
			assert(image_view_ptr);
			assert(image_view_ptr->layer_count == 1);

			Vulkan_ImageView *resolve_image_view_ptr = (Vulkan_ImageView *)opal_poolGetElement(&device_ptr->image_views, (Opal_PoolHandle)opal_attachment->resolve_texture_view);
			assert(resolve_image_view_ptr == NULL || resolve_image_view_ptr->layer_count == 1);

			width = max(width, image_view_ptr->width);
			height = max(height, image_view_ptr->height);

			attachment->sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
			attachment->imageView = image_view_ptr->image_view;
			attachment->imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

			if (resolve_image_view_ptr)
			{
				attachment->resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
				attachment->resolveImageView = resolve_image_view_ptr->image_view;
				attachment->resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			}

			attachment->loadOp = vulkan_helperToLoadOp(opal_attachment->load_op);
			attachment->storeOp = vulkan_helperToStoreOp(opal_attachment->store_op);

			assert(sizeof(VkClearValue) == sizeof(Opal_ClearValue));
			memcpy(&attachment->clearValue, &opal_attachment->clear_value, sizeof(VkClearValue));
		}
	}

	if (framebuffer->depth_stencil_attachment)
	{
		const Opal_FramebufferAttachment *opal_attachment = framebuffer->depth_stencil_attachment;
		assert(opal_attachment->resolve_texture_view == OPAL_NULL_HANDLE);

		vulkan_depth_stencil_attachment = (VkRenderingAttachmentInfo *)(device_ptr->bump.data + depth_stencil_offset);
		memset(vulkan_depth_stencil_attachment, 0, sizeof(VkRenderingAttachmentInfo));

		vulkan_depth_stencil_attachment->sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		Vulkan_ImageView *image_view_ptr = (Vulkan_ImageView *)opal_poolGetElement(&device_ptr->image_views, (Opal_PoolHandle)opal_attachment->texture_view);
		assert(image_view_ptr);
		assert(image_view_ptr->layer_count == 1);

		width = max(width, image_view_ptr->width);
		height = max(height, image_view_ptr->height);
		depth_stencil_aspect_mask = image_view_ptr->aspect_mask;

		vulkan_depth_stencil_attachment->sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		vulkan_depth_stencil_attachment->imageView = image_view_ptr->image_view;
		vulkan_depth_stencil_attachment->imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

		vulkan_depth_stencil_attachment->loadOp = vulkan_helperToLoadOp(opal_attachment->load_op);
		vulkan_depth_stencil_attachment->storeOp = vulkan_helperToStoreOp(opal_attachment->store_op);

		assert(sizeof(VkClearValue) == sizeof(Opal_ClearValue));
		memcpy(&vulkan_depth_stencil_attachment->clearValue, &opal_attachment->clear_value, sizeof(VkClearValue));
	}

	VkRenderingInfo rendering_info = {0};
	rendering_info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
	rendering_info.renderArea.extent.width = width;
	rendering_info.renderArea.extent.height = height;
	rendering_info.layerCount = 1;
	rendering_info.colorAttachmentCount = framebuffer->num_color_attachments;
	rendering_info.pColorAttachments = vulkan_color_attachments;
	rendering_info.pDepthAttachment = vulkan_depth_stencil_attachment;

	if (vulkan_depth_stencil_attachment && (depth_stencil_aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT))
		rendering_info.pStencilAttachment = vulkan_depth_stencil_attachment;

	device_ptr->vk.vkCmdBeginRenderingKHR(command_buffer_ptr->command_buffer, &rendering_info);

	command_buffer_ptr->pass = VULKAN_PASS_TYPE_GRAPHICS;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdGraphicsSetPipelineLayout(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_GRAPHICS);

	command_buffer_ptr->pipeline_layout = pipeline_layout;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdGraphicsSetPipeline(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_GraphicsPipeline pipeline)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	Vulkan_GraphicsPipeline *pipeline_ptr = (Vulkan_GraphicsPipeline *)opal_poolGetElement(&device_ptr->graphics_pipelines, (Opal_PoolHandle)pipeline);
	assert(pipeline_ptr);

	device_ptr->vk.vkCmdBindPipeline(command_buffer_ptr->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_ptr->pipeline);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdGraphicsSetDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	vulkan_cmdSetDescriptorSet(device_ptr, command_buffer_ptr, VK_PIPELINE_BIND_POINT_GRAPHICS, index, descriptor_set);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdGraphicsSetDynamicDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	vulkan_cmdSetDynamicDescriptorSet(device_ptr, command_buffer_ptr, VK_PIPELINE_BIND_POINT_GRAPHICS, descriptor_set, num_dynamic_offsets, dynamic_offsets);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdGraphicsSetVertexBuffers(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t first_index, uint32_t num_vertex_buffers, const Opal_VertexBufferView *vertex_buffers)
{
	assert(this);
	assert(command_buffer);
	assert(num_vertex_buffers > 0);
	assert(vertex_buffers);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	opal_bumpReset(&device_ptr->bump);
	uint32_t buffers_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkBuffer) * num_vertex_buffers);
	uint32_t offsets_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkDeviceSize) * num_vertex_buffers);

	VkBuffer *buffers = (VkBuffer *)(device_ptr->bump.data + buffers_offset);
	VkDeviceSize *offsets = (VkDeviceSize *)(device_ptr->bump.data + offsets_offset);

	for (uint32_t i = 0; i < num_vertex_buffers; ++i)
	{
		Vulkan_Buffer *buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)vertex_buffers[i].buffer);
		assert(buffer_ptr);

		buffers[i] = buffer_ptr->buffer;
		offsets[i] = vertex_buffers[i].offset;
	}
	
	device_ptr->vk.vkCmdBindVertexBuffers(command_buffer_ptr->command_buffer, first_index, num_vertex_buffers, buffers, offsets);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdGraphicsSetIndexBuffer(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_IndexBufferView index_buffer)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_GRAPHICS);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	Vulkan_Buffer *buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)index_buffer.buffer);
	assert(buffer_ptr);

	VkIndexType index_type = vulkan_helperToIndexType(index_buffer.format);

	device_ptr->vk.vkCmdBindIndexBuffer(command_buffer_ptr->command_buffer, buffer_ptr->buffer, index_buffer.offset, index_type);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdGraphicsSetViewport(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_Viewport viewport)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_GRAPHICS);

	VkViewport vulkan_viewport = {0};
	vulkan_viewport.x = viewport.x;
	vulkan_viewport.y = viewport.y;
	vulkan_viewport.width = viewport.width;
	vulkan_viewport.height = viewport.height;
	vulkan_viewport.minDepth = viewport.min_depth;
	vulkan_viewport.maxDepth = viewport.max_depth;

	device_ptr->vk.vkCmdSetViewport(command_buffer_ptr->command_buffer, 0, 1, &vulkan_viewport);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdGraphicsSetScissor(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_GRAPHICS);

	VkRect2D rect = {0};
	rect.offset.x = x;
	rect.offset.y = y;
	rect.extent.width = width;
	rect.extent.height = height;

	device_ptr->vk.vkCmdSetScissor(command_buffer_ptr->command_buffer, 0, 1, &rect);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdGraphicsDraw(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_vertices, uint32_t num_instances, uint32_t base_vertex, uint32_t base_instance)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_GRAPHICS);

	device_ptr->vk.vkCmdDraw(command_buffer_ptr->command_buffer, num_vertices, num_instances, base_vertex, base_instance);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdGraphicsDrawIndexed(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_indices, uint32_t num_instances, uint32_t base_index, int32_t vertex_offset, uint32_t base_instance)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_GRAPHICS);

	device_ptr->vk.vkCmdDrawIndexed(command_buffer_ptr->command_buffer, num_indices, num_instances, base_index, vertex_offset, base_instance);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdGraphicsMeshletDispatch(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_threadgroups_x, uint32_t num_threadgroups_y, uint32_t num_threadgroups_z)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_GRAPHICS);

	device_ptr->vk.vkCmdDrawMeshTasksEXT(command_buffer_ptr->command_buffer, num_threadgroups_x, num_threadgroups_y, num_threadgroups_z);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdEndGraphicsPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_GRAPHICS);

	device_ptr->vk.vkCmdEndRenderingKHR(command_buffer_ptr->command_buffer);
	command_buffer_ptr->pass = VULKAN_PASS_TYPE_NONE;

	if (barriers != NULL)
		vulkan_cmdPipelineBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdBeginComputePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_NONE);

	if (barriers != NULL)
		vulkan_cmdPipelineBarrier(device_ptr, command_buffer_ptr, barriers);

	command_buffer_ptr->pass = VULKAN_PASS_TYPE_COMPUTE;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdComputeSetPipelineLayout(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_COMPUTE);

	command_buffer_ptr->pipeline_layout = pipeline_layout;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdComputeSetPipeline(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_GraphicsPipeline pipeline)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_COMPUTE);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	Vulkan_ComputePipeline *pipeline_ptr = (Vulkan_ComputePipeline *)opal_poolGetElement(&device_ptr->compute_pipelines, (Opal_PoolHandle)pipeline);
	assert(pipeline_ptr);

	device_ptr->vk.vkCmdBindPipeline(command_buffer_ptr->command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_ptr->pipeline);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdComputeSetDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_COMPUTE);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	vulkan_cmdSetDescriptorSet(device_ptr, command_buffer_ptr, VK_PIPELINE_BIND_POINT_COMPUTE, index, descriptor_set);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdComputeSetDynamicDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_COMPUTE);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	vulkan_cmdSetDynamicDescriptorSet(device_ptr, command_buffer_ptr, VK_PIPELINE_BIND_POINT_COMPUTE, descriptor_set, num_dynamic_offsets, dynamic_offsets);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdComputeMemoryBarrier(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_MemoryBarrierDesc *barriers)
{
	assert(this);
	assert(command_buffer);
	assert(barriers);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_COMPUTE);

	vulkan_cmdStageBarrier(device_ptr, command_buffer_ptr, barriers, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdComputeDispatch(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t num_threadgroups_x, uint32_t num_threadgroups_y, uint32_t num_threadgroups_z)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_COMPUTE);

	device_ptr->vk.vkCmdDispatch(command_buffer_ptr->command_buffer, num_threadgroups_x, num_threadgroups_y, num_threadgroups_z);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdEndComputePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_COMPUTE);

	command_buffer_ptr->pass = VULKAN_PASS_TYPE_NONE;

	if (barriers != NULL)
		vulkan_cmdPipelineBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdBeginRaytracePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_NONE);

	if (barriers != NULL)
		vulkan_cmdPipelineBarrier(device_ptr, command_buffer_ptr, barriers);

	command_buffer_ptr->pass = VULKAN_PASS_TYPE_RAYTRACE;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdRaytraceSetPipelineLayout(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_PipelineLayout pipeline_layout)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_RAYTRACE);

	command_buffer_ptr->pipeline_layout = pipeline_layout;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdRaytraceSetPipeline(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_GraphicsPipeline pipeline)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_RAYTRACE);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	Vulkan_RaytracePipeline *pipeline_ptr = (Vulkan_RaytracePipeline *)opal_poolGetElement(&device_ptr->raytrace_pipelines, (Opal_PoolHandle)pipeline);
	assert(pipeline_ptr);

	device_ptr->vk.vkCmdBindPipeline(command_buffer_ptr->command_buffer, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipeline_ptr->pipeline);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdRaytraceSetDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t index, Opal_DescriptorSet descriptor_set)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_RAYTRACE);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	vulkan_cmdSetDescriptorSet(device_ptr, command_buffer_ptr, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, index, descriptor_set);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdRaytraceSetDynamicDescriptorSet(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_DescriptorSet descriptor_set, uint32_t num_dynamic_offsets, const uint32_t *dynamic_offsets)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_RAYTRACE);
	assert(command_buffer_ptr->pipeline_layout != OPAL_NULL_HANDLE);

	vulkan_cmdSetDynamicDescriptorSet(device_ptr, command_buffer_ptr, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, descriptor_set, num_dynamic_offsets, dynamic_offsets);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdRaytraceSetShaderBindingTable(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_ShaderBindingTable shader_binding_table)
{
	assert(this);
	assert(command_buffer);
	assert(shader_binding_table);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_RAYTRACE);

	Vulkan_ShaderBindingTable *shader_binding_table_ptr = (Vulkan_ShaderBindingTable *)opal_poolGetElement(&device_ptr->shader_binding_tables, (Opal_PoolHandle)shader_binding_table);
	assert(shader_binding_table_ptr);
	assert(shader_binding_table_ptr->buffer != VK_NULL_HANDLE);
	assert(shader_binding_table_ptr->buffer_ptr != NULL);

	command_buffer_ptr->raygen_entry = shader_binding_table_ptr->raygen_entry;
	command_buffer_ptr->intersection_entry = shader_binding_table_ptr->intersection_entry;
	command_buffer_ptr->miss_entry = shader_binding_table_ptr->miss_entry;

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdRaytraceMemoryBarrier(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_MemoryBarrierDesc *barriers)
{
	assert(this);
	assert(command_buffer);
	assert(barriers);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_RAYTRACE);

	vulkan_cmdStageBarrier(device_ptr, command_buffer_ptr, barriers, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdRaytraceDispatch(Opal_Device this, Opal_CommandBuffer command_buffer, uint32_t width, uint32_t height, uint32_t depth)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_RAYTRACE);

	uint32_t handle_size = device_ptr->raytrace_properties.shaderGroupHandleSize;
	uint32_t handle_alignment = device_ptr->raytrace_properties.shaderGroupHandleAlignment;

	uint32_t aligned_handle_size = alignUp(handle_size, handle_alignment);

	VkStridedDeviceAddressRegionKHR vulkan_raygen_entry = {0};
	VkStridedDeviceAddressRegionKHR vulkan_miss_entry = {0};
	VkStridedDeviceAddressRegionKHR vulkan_intersection_entry = {0};
	VkStridedDeviceAddressRegionKHR vulkan_callable_entry = {0};

	if (command_buffer_ptr->raygen_entry > 0)
	{
		assert(isAlignedul(command_buffer_ptr->raygen_entry, device_ptr->raytrace_properties.shaderGroupBaseAlignment));

		vulkan_raygen_entry.deviceAddress = command_buffer_ptr->raygen_entry;
		vulkan_raygen_entry.size = aligned_handle_size;
		vulkan_raygen_entry.stride = aligned_handle_size;
	}

	if (command_buffer_ptr->miss_entry > 0)
	{
		assert(isAlignedul(command_buffer_ptr->miss_entry, device_ptr->raytrace_properties.shaderGroupBaseAlignment));

		vulkan_miss_entry.deviceAddress = command_buffer_ptr->miss_entry;
		vulkan_miss_entry.size = aligned_handle_size;
		vulkan_miss_entry.stride = aligned_handle_size;
	}

	if (command_buffer_ptr->intersection_entry > 0)
	{
		assert(isAlignedul(command_buffer_ptr->intersection_entry, device_ptr->raytrace_properties.shaderGroupBaseAlignment));

		vulkan_intersection_entry.deviceAddress = command_buffer_ptr->intersection_entry;
		vulkan_intersection_entry.size = aligned_handle_size;
		vulkan_intersection_entry.stride = aligned_handle_size;
	}

	device_ptr->vk.vkCmdTraceRaysKHR(command_buffer_ptr->command_buffer, &vulkan_raygen_entry, &vulkan_miss_entry, &vulkan_intersection_entry, &vulkan_callable_entry, width, height, depth);
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdEndRaytracePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_RAYTRACE);

	command_buffer_ptr->pass = VULKAN_PASS_TYPE_NONE;

	if (barriers != NULL)
		vulkan_cmdPipelineBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdBeginCopyPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_NONE);

	if (barriers != NULL)
		vulkan_cmdPipelineBarrier(device_ptr, command_buffer_ptr, barriers);

	command_buffer_ptr->pass = VULKAN_PASS_TYPE_COPY;
	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdCopyBufferToBuffer(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_Buffer src_buffer, uint64_t src_offset, Opal_Buffer dst_buffer, uint64_t dst_offset, uint64_t size)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_COPY);

	Vulkan_Buffer *src_buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)src_buffer);
	assert(src_buffer_ptr);

	Vulkan_Buffer *dst_buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)dst_buffer);
	assert(dst_buffer_ptr);

	VkBufferCopy copy_region = {0};
	copy_region.srcOffset = src_offset;
	copy_region.dstOffset = dst_offset;
	copy_region.size = size;

	device_ptr->vk.vkCmdCopyBuffer(command_buffer_ptr->command_buffer, src_buffer_ptr->buffer, dst_buffer_ptr->buffer, 1, &copy_region);

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdCopyBufferToTexture(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_BufferTextureRegion src, Opal_TextureRegion dst, Opal_Extent3D size)
{
	assert(this);
	assert(command_buffer);
	assert(src.slice_size >= (uint64_t)src.row_size * src.num_rows);
	assert(src.slice_size % src.row_size == 0);
	assert(dst.layer_count > 0);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_COPY);

	Vulkan_Buffer *src_buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)src.buffer);
	assert(src_buffer_ptr);

	Vulkan_Image *dst_image_ptr = (Vulkan_Image *)opal_poolGetElement(&device_ptr->images, (Opal_PoolHandle)dst.texture);
	assert(dst_image_ptr);
	assert(dst.mip < dst_image_ptr->mip_count);
	assert(dst.base_layer + dst.layer_count <= dst_image_ptr->layer_count);
	assert(dst_image_ptr->type == VK_IMAGE_TYPE_3D || (dst.offset.z == 0 && size.depth == 1));

	Opal_FormatBlock block = opal_formatGetBlock(opal_formatToPlaneCopyFormat(dst_image_ptr->format, dst.plane));
	assert(block.size > 0);

	VkBufferImageCopy copy_region = {0};
	copy_region.bufferRowLength = src.row_size / block.size * block.width;
	copy_region.bufferImageHeight = (uint32_t)(src.slice_size / src.row_size) * block.height;
	copy_region.bufferOffset = src.offset;
	copy_region.imageExtent.width = size.width;
	copy_region.imageExtent.height = size.height;
	copy_region.imageExtent.depth = size.depth;
	copy_region.imageOffset.x = dst.offset.x;
	copy_region.imageOffset.y = dst.offset.y;
	copy_region.imageOffset.z = dst.offset.z;
	copy_region.imageSubresource.aspectMask = vulkan_helperToImagePlaneAspectMask(dst_image_ptr->format, dst.plane, 1);
	copy_region.imageSubresource.mipLevel = dst.mip;
	copy_region.imageSubresource.baseArrayLayer = dst.base_layer;
	copy_region.imageSubresource.layerCount = dst.layer_count;

	device_ptr->vk.vkCmdCopyBufferToImage(command_buffer_ptr->command_buffer, src_buffer_ptr->buffer, dst_image_ptr->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy_region);

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdCopyTextureToBuffer(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_TextureRegion src, Opal_BufferTextureRegion dst, Opal_Extent3D size)
{
	assert(this);
	assert(command_buffer);
	assert(src.layer_count > 0);
	assert(dst.slice_size >= (uint64_t)dst.row_size * dst.num_rows);
	assert(dst.slice_size % dst.row_size == 0);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_COPY);

	Vulkan_Image *src_image_ptr = (Vulkan_Image *)opal_poolGetElement(&device_ptr->images, (Opal_PoolHandle)src.texture);
	assert(src_image_ptr);
	assert(src.mip < src_image_ptr->mip_count);
	assert(src.base_layer + src.layer_count <= src_image_ptr->layer_count);
	assert(src_image_ptr->type == VK_IMAGE_TYPE_3D || (src.offset.z == 0 && size.depth == 1));

	Vulkan_Buffer *dst_buffer_ptr = (Vulkan_Buffer *)opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)dst.buffer);
	assert(dst_buffer_ptr);

	Opal_FormatBlock block = opal_formatGetBlock(opal_formatToPlaneCopyFormat(src_image_ptr->format, src.plane));
	assert(block.size > 0);

	VkBufferImageCopy copy_region = {0};
	copy_region.bufferRowLength = dst.row_size / block.size * block.width;
	copy_region.bufferImageHeight = (uint32_t)(dst.slice_size / dst.row_size) * block.height;
	copy_region.bufferOffset = dst.offset;
	copy_region.imageExtent.width = size.width;
	copy_region.imageExtent.height = size.height;
	copy_region.imageExtent.depth = size.depth;
	copy_region.imageOffset.x = src.offset.x;
	copy_region.imageOffset.y = src.offset.y;
	copy_region.imageOffset.z = src.offset.z;
	copy_region.imageSubresource.aspectMask = vulkan_helperToImagePlaneAspectMask(src_image_ptr->format, src.plane, 1);
	copy_region.imageSubresource.mipLevel = src.mip;
	copy_region.imageSubresource.baseArrayLayer = src.base_layer;
	copy_region.imageSubresource.layerCount = src.layer_count;

	device_ptr->vk.vkCmdCopyImageToBuffer(command_buffer_ptr->command_buffer, src_image_ptr->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_buffer_ptr->buffer, 1, &copy_region);

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdCopyTextureToTexture(Opal_Device this, Opal_CommandBuffer command_buffer, Opal_TextureRegion src, Opal_TextureRegion dst, Opal_Extent3D size)
{
	assert(this);
	assert(command_buffer);
	assert(src.plane == 0);
	assert(src.layer_count > 0);
	assert(dst.plane == 0);
	assert(dst.layer_count > 0);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_COPY);

	Vulkan_Image *src_image_ptr = (Vulkan_Image *)opal_poolGetElement(&device_ptr->images, (Opal_PoolHandle)src.texture);
	assert(src_image_ptr);
	assert(src.mip < src_image_ptr->mip_count);
	assert(src.base_layer + src.layer_count <= src_image_ptr->layer_count);
	assert(src_image_ptr->type == VK_IMAGE_TYPE_3D || src.offset.z == 0);

	Vulkan_Image *dst_image_ptr = (Vulkan_Image *)opal_poolGetElement(&device_ptr->images, (Opal_PoolHandle)dst.texture);
	assert(dst_image_ptr);
	assert(dst.mip < dst_image_ptr->mip_count);
	assert(dst.base_layer + dst.layer_count <= dst_image_ptr->layer_count);
	assert(dst_image_ptr->type == VK_IMAGE_TYPE_3D || dst.offset.z == 0);

	assert(src_image_ptr->aspect_mask == dst_image_ptr->aspect_mask);
	assert(src_image_ptr->type == VK_IMAGE_TYPE_3D || dst_image_ptr->type == VK_IMAGE_TYPE_3D || size.depth == 1);
	assert(((src_image_ptr->type == VK_IMAGE_TYPE_3D) ? size.depth : src.layer_count) == ((dst_image_ptr->type == VK_IMAGE_TYPE_3D) ? size.depth : dst.layer_count));

	VkImageCopy copy_region = {0};
	copy_region.extent.width = size.width;
	copy_region.extent.height = size.height;
	copy_region.extent.depth = size.depth;

	copy_region.srcOffset.x = src.offset.x;
	copy_region.srcOffset.y = src.offset.y;
	copy_region.srcOffset.z = src.offset.z;

	copy_region.srcSubresource.aspectMask = src_image_ptr->aspect_mask;
	copy_region.srcSubresource.mipLevel = src.mip;
	copy_region.srcSubresource.baseArrayLayer = src.base_layer;
	copy_region.srcSubresource.layerCount = src.layer_count;

	copy_region.dstOffset.x = dst.offset.x;
	copy_region.dstOffset.y = dst.offset.y;
	copy_region.dstOffset.z = dst.offset.z;

	copy_region.dstSubresource.aspectMask = dst_image_ptr->aspect_mask;
	copy_region.dstSubresource.mipLevel = dst.mip;
	copy_region.dstSubresource.baseArrayLayer = dst.base_layer;
	copy_region.dstSubresource.layerCount = dst.layer_count;

	device_ptr->vk.vkCmdCopyImage(command_buffer_ptr->command_buffer, src_image_ptr->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_image_ptr->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy_region);

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdEndCopyPass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_COPY);

	command_buffer_ptr->pass = VULKAN_PASS_TYPE_NONE;

	if (barriers != NULL)
		vulkan_cmdPipelineBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdBeginAccelerationStructurePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_NONE);

	if (barriers != NULL)
		vulkan_cmdPipelineBarrier(device_ptr, command_buffer_ptr, barriers);

	command_buffer_ptr->pass = VULKAN_PASS_TYPE_ACCELERATION_STRUCTURE;

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdAccelerationStructureBuild(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_AccelerationStructureBuildDesc *desc)
{
	assert(this);
	assert(command_buffer);
	assert(desc);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_ACCELERATION_STRUCTURE);

	VkCommandBuffer vulkan_command_buffer = command_buffer_ptr->command_buffer;

	uint32_t num_entries = 1;
	if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL)
		num_entries = desc->input.bottom_level.num_geometries;

	opal_bumpReset(&device_ptr->bump);
	uint32_t entries_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkAccelerationStructureGeometryKHR) * num_entries);
	uint32_t build_ranges_offset = opal_bumpAlloc(&device_ptr->bump, sizeof(VkAccelerationStructureBuildRangeInfoKHR) * num_entries);

	VkAccelerationStructureGeometryKHR *entries = (VkAccelerationStructureGeometryKHR *)(device_ptr->bump.data + entries_offset);
	memset(entries, 0, sizeof(VkAccelerationStructureGeometryKHR) * num_entries);

	VkAccelerationStructureBuildRangeInfoKHR *build_ranges = (VkAccelerationStructureBuildRangeInfoKHR *)(device_ptr->bump.data + build_ranges_offset);
	memset(build_ranges, 0, sizeof(VkAccelerationStructureBuildRangeInfoKHR) * num_entries);

	const Vulkan_AccelerationStructure *dst_acceleration_structure_ptr = opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)desc->dst_acceleration_structure);
	assert(dst_acceleration_structure_ptr);

	const Vulkan_Buffer *scratch_buffer_ptr = opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)desc->scratch_buffer.buffer);
	assert(scratch_buffer_ptr);

	VkAccelerationStructureBuildGeometryInfoKHR build_info = {0};
	build_info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	build_info.type = vulkan_helperToAccelerationStructureType(desc->type);
	build_info.flags = vulkan_helperToAccelerationStructureBuildFlags(desc->build_flags);
	build_info.mode = vulkan_helperToAccelerationStructureBuildMode(desc->build_mode);
	build_info.dstAccelerationStructure = dst_acceleration_structure_ptr->acceleration_structure;

	if (desc->src_acceleration_structure)
	{
		const Vulkan_AccelerationStructure *src_acceleration_structure_ptr = opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)desc->src_acceleration_structure);
		assert(src_acceleration_structure_ptr);

		build_info.srcAccelerationStructure = src_acceleration_structure_ptr->acceleration_structure;
	}

	build_info.pGeometries = entries;
	build_info.geometryCount = 1;
	if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL)
		build_info.geometryCount = desc->input.bottom_level.num_geometries;

	build_info.scratchData.deviceAddress = scratch_buffer_ptr->device_address + desc->scratch_buffer.offset;

	if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL)
	{
		for (uint32_t j = 0; j < build_info.geometryCount; ++j)
		{
			const Opal_AccelerationStructureGeometry *opal_geometry = &desc->input.bottom_level.geometries[j];
			VkAccelerationStructureGeometryKHR *geometry = &entries[j];
			VkAccelerationStructureBuildRangeInfoKHR *build_range = &build_ranges[j];

			geometry->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
			geometry->geometryType = vulkan_helperToAccelerationStructureGeometryType(opal_geometry->type);
			geometry->flags = vulkan_helperToAccelerationStructureGeometryFlags(opal_geometry->flags);

			if (opal_geometry->type == OPAL_ACCELERATION_STRUCTURE_GEOMETRY_TYPE_TRIANGLES)
			{
				const Opal_AccelerationStructureGeometryDataTriangles *opal_triangles = &opal_geometry->data.triangles;
				VkAccelerationStructureGeometryTrianglesDataKHR *triangles = &geometry->geometry.triangles;

				const Vulkan_Buffer *vertex_buffer_ptr = opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)opal_triangles->vertex_buffer.buffer);
				assert(vertex_buffer_ptr);

				triangles->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
				triangles->vertexFormat = vulkan_helperToVertexFormat(opal_triangles->vertex_format);
				triangles->vertexData.deviceAddress = vertex_buffer_ptr->device_address + opal_triangles->vertex_buffer.offset;
				triangles->vertexStride = opal_triangles->vertex_stride;
				triangles->maxVertex = opal_triangles->num_vertices - 1;
				triangles->indexType = vulkan_helperToIndexType(opal_triangles->index_format);

				build_range->primitiveCount = opal_triangles->num_vertices / 3;

				if (opal_triangles->index_buffer.buffer != OPAL_NULL_HANDLE)
				{
					const Vulkan_Buffer *index_buffer_ptr = opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)opal_triangles->index_buffer.buffer);
					assert(index_buffer_ptr);

					triangles->indexData.deviceAddress = index_buffer_ptr->device_address + opal_triangles->index_buffer.offset;

					build_range->primitiveCount = opal_triangles->num_indices / 3;
				}
			}
			else if (opal_geometry->type == OPAL_ACCELERATION_STRUCTURE_GEOMETRY_TYPE_AABBS)
			{
				const Opal_AccelerationStructureGeometryDataAABBs *opal_aabbs = &opal_geometry->data.aabbs;
				VkAccelerationStructureGeometryAabbsDataKHR *aabbs = &geometry->geometry.aabbs;

				Vulkan_Buffer *entries_buffer_ptr = opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)opal_aabbs->entries_buffer.buffer);
				assert(entries_buffer_ptr);

				aabbs->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
				aabbs->stride = opal_aabbs->stride;
				aabbs->data.deviceAddress = entries_buffer_ptr->device_address + opal_aabbs->entries_buffer.offset;

				build_range->primitiveCount = opal_aabbs->num_entries;
			}
			else
				assert(0);
		}
	}
	else if (desc->type == OPAL_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL)
	{
		VkAccelerationStructureGeometryKHR *geometry = &entries[0];
		VkAccelerationStructureBuildRangeInfoKHR *build_range = &build_ranges[0];
		const Opal_AccelerationStructureBuildInputTopLevel *input = &desc->input.top_level;

		Vulkan_Buffer *instances_buffer_ptr = opal_poolGetElement(&device_ptr->buffers, (Opal_PoolHandle)input->instance_buffer.buffer);
		assert(instances_buffer_ptr);

		geometry->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
		geometry->geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;

		VkAccelerationStructureGeometryInstancesDataKHR *instances = &geometry->geometry.instances;
		instances->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
		instances->arrayOfPointers = VK_FALSE;
		instances->data.deviceAddress = instances_buffer_ptr->device_address + input->instance_buffer.offset;

		build_range->primitiveCount = input->num_instances;
	}
	else
		assert(0);

	device_ptr->vk.vkCmdBuildAccelerationStructuresKHR(vulkan_command_buffer, 1, &build_info, &build_ranges);

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdAccelerationStructureCopy(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_AccelerationStructureCopyDesc *desc)
{
	assert(this);
	assert(command_buffer);
	assert(desc);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_ACCELERATION_STRUCTURE);

	const Vulkan_AccelerationStructure *src_ptr = opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)desc->src_acceleration_structure);
	assert(src_ptr);

	const Vulkan_AccelerationStructure *dst_ptr = opal_poolGetElement(&device_ptr->acceleration_structures, (Opal_PoolHandle)desc->dst_acceleration_structure);
	assert(dst_ptr);

	VkCopyAccelerationStructureInfoKHR copy_info = {0};
	copy_info.sType = VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR;
	copy_info.src = src_ptr->acceleration_structure;
	copy_info.dst = dst_ptr->acceleration_structure;
	copy_info.mode = vulkan_helperToAccelerationStructureCopyMode(desc->copy_mode);

	device_ptr->vk.vkCmdCopyAccelerationStructureKHR(command_buffer_ptr->command_buffer, &copy_info);

	return OPAL_SUCCESS;
}

static Opal_Result vulkan_deviceCmdEndAccelerationStructurePass(Opal_Device this, Opal_CommandBuffer command_buffer, const Opal_PassBarriersDesc *barriers)
{
	assert(this);
	assert(command_buffer);

	Vulkan_Device *device_ptr = (Vulkan_Device *)this;

	Vulkan_CommandBuffer *command_buffer_ptr = (Vulkan_CommandBuffer *)opal_poolGetElement(&device_ptr->command_buffers, (Opal_PoolHandle)command_buffer);
	assert(command_buffer_ptr);
	assert(command_buffer_ptr->pass == VULKAN_PASS_TYPE_ACCELERATION_STRUCTURE);

	command_buffer_ptr->pass = VULKAN_PASS_TYPE_NONE;

	if (barriers != NULL)
		vulkan_cmdPipelineBarrier(device_ptr, command_buffer_ptr, barriers);

	return OPAL_SUCCESS;
}

/*
 */
static Opal_DeviceTable device_vtbl =
{
	vulkan_deviceGetInfo,
	vulkan_deviceGetQueue,
	vulkan_deviceGetAccelerationStructurePrebuildInfo,
	vulkan_deviceGetBufferTextureLayout,
	vulkan_deviceGetSupportedSurfaceFormats,
	vulkan_deviceGetSupportedPresentModes,
	vulkan_deviceGetPreferredSurfaceFormat,
	vulkan_deviceGetPreferredSurfacePresentMode,

	vulkan_deviceCreateSemaphore,
	vulkan_deviceCreateFence,
	vulkan_deviceCreateBuffer,
	vulkan_deviceCreateTexture,
	vulkan_deviceCreateTextureView,
	vulkan_deviceCreateSampler,
	vulkan_deviceCreateAccelerationStructure,
	vulkan_deviceCreateShaderBindingTable,
	vulkan_deviceCreateCommandAllocator,
	vulkan_deviceCreateCommandBuffer,
	vulkan_deviceCreateShader,
	vulkan_deviceCreateDescriptorHeap,
	vulkan_deviceCreateDescriptorSetLayout,
	vulkan_deviceCreatePipelineLayout,
	vulkan_deviceCreateGraphicsPipeline,
	vulkan_deviceCreateMeshletPipeline,
	vulkan_deviceCreateComputePipeline,
	vulkan_deviceCreateRaytracePipeline,
	vulkan_deviceCreateSwapchain,

	vulkan_deviceDestroySemaphore,
	vulkan_deviceDestroyFence,
	vulkan_deviceDestroyBuffer,
	vulkan_deviceDestroyTexture,
	vulkan_deviceDestroyTextureView,
	vulkan_deviceDestroySampler,
	vulkan_deviceDestroyAccelerationStructure,
	vulkan_deviceDestroyShaderBindingTable,
	vulkan_deviceDestroyCommandAllocator,
	vulkan_deviceDestroyCommandBuffer,
	vulkan_deviceDestroyShader,
	vulkan_deviceDestroyDescriptorHeap,
	vulkan_deviceDestroyDescriptorSetLayout,
	vulkan_deviceDestroyPipelineLayout,
	vulkan_deviceDestroyGraphicsPipeline,
	vulkan_deviceDestroyComputePipeline,
	vulkan_deviceDestroyRaytracePipeline,
	vulkan_deviceDestroySwapchain,
	vulkan_deviceDestroy,

	vulkan_deviceBuildShaderBindingTable,
	vulkan_deviceBuildAccelerationStructureInstanceBuffer,
	vulkan_deviceResetCommandAllocator,
	vulkan_deviceAllocateDescriptorSet,
	vulkan_deviceFreeDescriptorSet,
	vulkan_deviceMapBuffer,
	vulkan_deviceUnmapBuffer,
	vulkan_deviceWriteBuffer,
	vulkan_deviceUpdateDescriptorSet,
	vulkan_deviceBeginCommandBuffer,
	vulkan_deviceEndCommandBuffer,
	vulkan_deviceQuerySemaphore,
	vulkan_deviceSignalSemaphore,
	vulkan_deviceWaitSemaphore,
	vulkan_deviceWaitQueue,
	vulkan_deviceWaitIdle,
	vulkan_deviceSubmit,
	vulkan_deviceAcquire,
	vulkan_devicePresent,

	vulkan_deviceCmdSetDescriptorHeap,

	vulkan_deviceCmdBeginGraphicsPass,
	vulkan_deviceCmdGraphicsSetPipelineLayout,
	vulkan_deviceCmdGraphicsSetPipeline,
	vulkan_deviceCmdGraphicsSetDescriptorSet,
	vulkan_deviceCmdGraphicsSetDynamicDescriptorSet,
	vulkan_deviceCmdGraphicsSetVertexBuffers,
	vulkan_deviceCmdGraphicsSetIndexBuffer,
	vulkan_deviceCmdGraphicsSetViewport,
	vulkan_deviceCmdGraphicsSetScissor,
	vulkan_deviceCmdGraphicsDraw,
	vulkan_deviceCmdGraphicsDrawIndexed,
	vulkan_deviceCmdGraphicsMeshletDispatch,
	vulkan_deviceCmdEndGraphicsPass,

	vulkan_deviceCmdBeginComputePass,
	vulkan_deviceCmdComputeSetPipelineLayout,
	vulkan_deviceCmdComputeSetPipeline,
	vulkan_deviceCmdComputeSetDescriptorSet,
	vulkan_deviceCmdComputeSetDynamicDescriptorSet,
	vulkan_deviceCmdComputeMemoryBarrier,
	vulkan_deviceCmdComputeDispatch,
	vulkan_deviceCmdEndComputePass,

	vulkan_deviceCmdBeginRaytracePass,
	vulkan_deviceCmdRaytraceSetPipelineLayout,
	vulkan_deviceCmdRaytraceSetPipeline,
	vulkan_deviceCmdRaytraceSetDescriptorSet,
	vulkan_deviceCmdRaytraceSetDynamicDescriptorSet,
	vulkan_deviceCmdRaytraceSetShaderBindingTable,
	vulkan_deviceCmdRaytraceMemoryBarrier,
	vulkan_deviceCmdRaytraceDispatch,
	vulkan_deviceCmdEndRaytracePass,

	vulkan_deviceCmdBeginCopyPass,
	vulkan_deviceCmdCopyBufferToBuffer,
	vulkan_deviceCmdCopyBufferToTexture,
	vulkan_deviceCmdCopyTextureToBuffer,
	vulkan_deviceCmdCopyTextureToTexture,
	vulkan_deviceCmdEndCopyPass,

	vulkan_deviceCmdBeginAccelerationStructurePass,
	vulkan_deviceCmdAccelerationStructureBuild,
	vulkan_deviceCmdAccelerationStructureCopy,
	vulkan_deviceCmdEndAccelerationStructurePass,
};

/*
 */
Opal_Result vulkan_opalGetDeviceTable(Opal_DeviceTable *device_table)
{
	assert(device_table);

	memcpy(device_table, &device_vtbl, sizeof(Opal_DeviceTable));
	return OPAL_SUCCESS;
}

Opal_Result vulkan_deviceInitialize(Vulkan_Device *device_ptr, Vulkan_Instance *instance_ptr, VkPhysicalDevice physical_device, VkDevice device)
{
	assert(device_ptr);
	assert(instance_ptr);
	assert(physical_device != VK_NULL_HANDLE);
	assert(device != VK_NULL_HANDLE);

	// opal vtable
	device_ptr->vtbl = &device_vtbl;

	// vulkan vtable
	volkLoadDeviceTable(&device_ptr->vk, device);

	// data
	device_ptr->instance = instance_ptr;
	device_ptr->physical_device = physical_device;
	device_ptr->device = device;
	device_ptr->lost = VK_FALSE;

	// device properties
	memset(&device_ptr->descriptor_buffer_properties, 0, sizeof(VkPhysicalDeviceDescriptorBufferPropertiesEXT));
	device_ptr->descriptor_buffer_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT;

	memset(&device_ptr->raytrace_properties, 0, sizeof(VkPhysicalDeviceRayTracingPipelinePropertiesKHR));
	device_ptr->raytrace_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;
	device_ptr->raytrace_properties.pNext = &device_ptr->descriptor_buffer_properties;

	VkPhysicalDeviceProperties2 properties = {0};
	properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	properties.pNext = &device_ptr->raytrace_properties;

	vkGetPhysicalDeviceProperties2(physical_device, &properties);

	device_ptr->optimal_buffer_copy_offset_alignment = properties.properties.limits.optimalBufferCopyOffsetAlignment;
	device_ptr->optimal_buffer_copy_row_pitch_alignment = properties.properties.limits.optimalBufferCopyRowPitchAlignment;

	// max descriptor size
	size_t descriptor_sizes[] =
	{
		device_ptr->descriptor_buffer_properties.bufferCaptureReplayDescriptorDataSize,
		device_ptr->descriptor_buffer_properties.imageCaptureReplayDescriptorDataSize,
		device_ptr->descriptor_buffer_properties.imageViewCaptureReplayDescriptorDataSize,
		device_ptr->descriptor_buffer_properties.samplerCaptureReplayDescriptorDataSize,
		device_ptr->descriptor_buffer_properties.accelerationStructureCaptureReplayDescriptorDataSize,
		device_ptr->descriptor_buffer_properties.samplerDescriptorSize,
		device_ptr->descriptor_buffer_properties.combinedImageSamplerDescriptorSize,
		device_ptr->descriptor_buffer_properties.sampledImageDescriptorSize,
		device_ptr->descriptor_buffer_properties.storageImageDescriptorSize,
		device_ptr->descriptor_buffer_properties.uniformTexelBufferDescriptorSize,
		device_ptr->descriptor_buffer_properties.robustUniformTexelBufferDescriptorSize,
		device_ptr->descriptor_buffer_properties.storageTexelBufferDescriptorSize,
		device_ptr->descriptor_buffer_properties.robustStorageTexelBufferDescriptorSize,
		device_ptr->descriptor_buffer_properties.uniformBufferDescriptorSize,
		device_ptr->descriptor_buffer_properties.robustUniformBufferDescriptorSize,
		device_ptr->descriptor_buffer_properties.storageBufferDescriptorSize,
		device_ptr->descriptor_buffer_properties.robustStorageBufferDescriptorSize,
		device_ptr->descriptor_buffer_properties.inputAttachmentDescriptorSize,
		device_ptr->descriptor_buffer_properties.accelerationStructureDescriptorSize,
	};

	device_ptr->max_descriptor_size = descriptor_sizes[0];
	for (uint32_t i = 1; i < sizeof(descriptor_sizes) / sizeof(size_t); ++i)
		device_ptr->max_descriptor_size = max(device_ptr->max_descriptor_size, descriptor_sizes[i]);

	// supported pipeline stages
	Opal_DeviceInfo info = {0};
	vulkan_helperFillDeviceInfo(physical_device, &info);

	device_ptr->supported_pipeline_stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
	device_ptr->supported_pipeline_stages |= VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
	device_ptr->supported_pipeline_stages |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
	device_ptr->supported_pipeline_stages |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	device_ptr->supported_pipeline_stages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;

	if (info.features.tessellation_shader)
		device_ptr->supported_pipeline_stages |= VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;

	if (info.features.geometry_shader)
		device_ptr->supported_pipeline_stages |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;

	if (info.features.meshlet_pipeline)
		device_ptr->supported_pipeline_stages |= VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT;

	if (info.features.raytrace_pipeline)
		device_ptr->supported_pipeline_stages |= VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;

	// max dynamic descriptors
	device_ptr->max_dynamic_uniform_buffers = info.limits.max_dynamic_uniform_buffers;
	device_ptr->max_dynamic_storage_buffers = info.limits.max_dynamic_storage_buffers;
	device_ptr->max_dynamic_buffers = info.limits.max_dynamic_buffers;

	// allocator
#ifdef OPAL_HAS_VMA
	device_ptr->use_vma = instance_ptr->flags & OPAL_INSTANCE_CREATION_FLAGS_USE_VMA;

	if (device_ptr->use_vma > 0)
	{
		VmaVulkanFunctions vulkan_functions = {0};
		vulkan_functions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
		vulkan_functions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
		vulkan_functions.vkGetPhysicalDeviceProperties = vkGetPhysicalDeviceProperties;
		vulkan_functions.vkGetPhysicalDeviceMemoryProperties = vkGetPhysicalDeviceMemoryProperties;
		vulkan_functions.vkAllocateMemory = device_ptr->vk.vkAllocateMemory;
		vulkan_functions.vkFreeMemory = device_ptr->vk.vkFreeMemory;
		vulkan_functions.vkMapMemory = device_ptr->vk.vkMapMemory;
		vulkan_functions.vkUnmapMemory = device_ptr->vk.vkUnmapMemory;
		vulkan_functions.vkFlushMappedMemoryRanges = device_ptr->vk.vkFlushMappedMemoryRanges;
		vulkan_functions.vkInvalidateMappedMemoryRanges = device_ptr->vk.vkInvalidateMappedMemoryRanges;
		vulkan_functions.vkBindBufferMemory = device_ptr->vk.vkBindBufferMemory;
		vulkan_functions.vkBindImageMemory = device_ptr->vk.vkBindImageMemory;
		vulkan_functions.vkGetBufferMemoryRequirements = device_ptr->vk.vkGetBufferMemoryRequirements;
		vulkan_functions.vkGetImageMemoryRequirements = device_ptr->vk.vkGetImageMemoryRequirements;
		vulkan_functions.vkCreateBuffer = device_ptr->vk.vkCreateBuffer;
		vulkan_functions.vkDestroyBuffer = device_ptr->vk.vkDestroyBuffer;
		vulkan_functions.vkCreateImage = device_ptr->vk.vkCreateImage;
		vulkan_functions.vkDestroyImage = device_ptr->vk.vkDestroyImage;
		vulkan_functions.vkCmdCopyBuffer = device_ptr->vk.vkCmdCopyBuffer;
		vulkan_functions.vkGetBufferMemoryRequirements2KHR = device_ptr->vk.vkGetBufferMemoryRequirements2;
		vulkan_functions.vkGetImageMemoryRequirements2KHR = device_ptr->vk.vkGetImageMemoryRequirements2;
		vulkan_functions.vkBindBufferMemory2KHR = device_ptr->vk.vkBindBufferMemory2;
		vulkan_functions.vkBindImageMemory2KHR = device_ptr->vk.vkBindImageMemory2;
		vulkan_functions.vkGetPhysicalDeviceMemoryProperties2KHR = vkGetPhysicalDeviceMemoryProperties2;
		vulkan_functions.vkGetDeviceBufferMemoryRequirements = device_ptr->vk.vkGetDeviceBufferMemoryRequirements;
		vulkan_functions.vkGetDeviceImageMemoryRequirements = device_ptr->vk.vkGetDeviceImageMemoryRequirements;

		VmaAllocatorCreateInfo create_info = {0};
		create_info.device = device;
		create_info.flags = VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT | VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
		create_info.physicalDevice = physical_device;
		create_info.instance = instance_ptr->instance;
		create_info.pVulkanFunctions = &vulkan_functions;

		VkResult result = vmaCreateAllocator(&create_info, &device_ptr->vma_allocator);
		assert(result == VK_SUCCESS);
	}
	else
#endif
	{
		uint32_t buffer_image_granularity = (uint32_t)properties.properties.limits.bufferImageGranularity;

		Opal_Result result = vulkan_allocatorInitialize(device_ptr, instance_ptr->heap_size, instance_ptr->max_heap_allocations, instance_ptr->max_heaps, buffer_image_granularity);
		assert(result == OPAL_SUCCESS);

		OPAL_UNUSED(result);
	}

	// bump
	opal_bumpInitialize(&device_ptr->bump, 256);

	// pools
	opal_poolInitialize(&device_ptr->queues, sizeof(Vulkan_Queue), 32);
	opal_poolInitialize(&device_ptr->semaphores, sizeof(Vulkan_Semaphore), 32);
	opal_poolInitialize(&device_ptr->fences, sizeof(Vulkan_Fence), 32);
	opal_poolInitialize(&device_ptr->buffers, sizeof(Vulkan_Buffer), 32);
	opal_poolInitialize(&device_ptr->images, sizeof(Vulkan_Image), 32);
	opal_poolInitialize(&device_ptr->image_views, sizeof(Vulkan_ImageView), 32);
	opal_poolInitialize(&device_ptr->samplers, sizeof(Vulkan_Sampler), 32);
	opal_poolInitialize(&device_ptr->acceleration_structures, sizeof(Vulkan_AccelerationStructure), 32);
	opal_poolInitialize(&device_ptr->shader_binding_tables, sizeof(Vulkan_ShaderBindingTable), 32);
	opal_poolInitialize(&device_ptr->command_allocators, sizeof(Vulkan_CommandAllocator), 32);
	opal_poolInitialize(&device_ptr->command_buffers, sizeof(Vulkan_CommandBuffer), 32);
	opal_poolInitialize(&device_ptr->shaders, sizeof(Vulkan_Shader), 32);
	opal_poolInitialize(&device_ptr->descriptor_heaps, sizeof(Vulkan_DescriptorHeap), 32);
	opal_poolInitialize(&device_ptr->descriptor_set_layouts, sizeof(Vulkan_DescriptorSetLayout), 32);
	opal_poolInitialize(&device_ptr->descriptor_sets, sizeof(Vulkan_DescriptorSet), 32);
	opal_poolInitialize(&device_ptr->pipeline_layouts, sizeof(Vulkan_PipelineLayout), 32);
	opal_poolInitialize(&device_ptr->graphics_pipelines, sizeof(Vulkan_GraphicsPipeline), 32);
	opal_poolInitialize(&device_ptr->compute_pipelines, sizeof(Vulkan_ComputePipeline), 32);
	opal_poolInitialize(&device_ptr->raytrace_pipelines, sizeof(Vulkan_RaytracePipeline), 32);
	opal_poolInitialize(&device_ptr->swapchains, sizeof(Vulkan_Swapchain), 32);

	// queues
	const Vulkan_DeviceEnginesInfo *engines_info = &device_ptr->device_engines_info;

	for (uint32_t i = 0; i < OPAL_DEVICE_ENGINE_TYPE_ENUM_MAX; ++i)
	{
		uint32_t queue_count = engines_info->queue_counts[i];
		uint32_t queue_family = engines_info->queue_families[i];

		Vulkan_Queue queue = {0};
		queue.family_index = queue_family;

		Opal_Queue *queue_handles = (Opal_Queue *)malloc(sizeof(Opal_Queue) * queue_count);

		for (uint32_t j = 0; j < queue_count; j++)
		{
			device_ptr->vk.vkGetDeviceQueue(device, queue_family, j, &queue.queue);
			queue_handles[j] = (Opal_Queue)opal_poolAddElement(&device_ptr->queues, &queue);
		}

		device_ptr->queue_handles[i] = queue_handles;
	}

	return OPAL_SUCCESS;
}
