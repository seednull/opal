#include "opal_internal.h"

#include <assert.h>

static uint32_t device_type_default_scores[] =
{
	1000,
	100,
	0,
	0,
	0,
};

static uint32_t device_type_high_performance_scores[] =
{
	1000,
	100,
	0,
	0,
	0,
};

static uint32_t device_type_low_power_scores[] =
{
	100,
	1000,
	0,
	0,
	0,
};

/*
 */
uint32_t opal_evaluateDevice(const Opal_DeviceInfo *info, Opal_DeviceHint hint)
{
	assert(info);
	
	uint32_t score = 0;

	switch (hint)
	{
		case OPAL_DEVICE_HINT_PREFER_HIGH_PERFORMANCE: score += device_type_high_performance_scores[info->device_type]; break;
		case OPAL_DEVICE_HINT_PREFER_LOW_POWER: score += device_type_low_power_scores[info->device_type]; break;
		default: score += device_type_default_scores[info->device_type]; break;
	}

	score += info->features.tessellation_shader;
	score += info->features.geometry_shader;
	score += info->features.compute_pipeline * 10;
	score += info->features.meshlet_pipeline * 10;
	score += info->features.raytrace_pipeline * 10;

	return score;
}

Opal_FormatBlock opal_formatGetBlock(Opal_TextureFormat format)
{
	static Opal_FormatBlock format_blocks[] =
	{
		{0, 0, 0},

		// 8-bit formats
		{1, 1, 1}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1},
		{2, 1, 1}, {2, 1, 1}, {2, 1, 1}, {2, 1, 1},
		{4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1},

		// 16-bit formats
		{2, 1, 1}, {2, 1, 1}, {2, 1, 1},
		{4, 1, 1}, {4, 1, 1}, {4, 1, 1},
		{8, 1, 1}, {8, 1, 1}, {8, 1, 1},

		// 32-bit formats
		{4, 1, 1}, {4, 1, 1}, {4, 1, 1},
		{8, 1, 1}, {8, 1, 1}, {8, 1, 1},
		{16, 1, 1}, {16, 1, 1}, {16, 1, 1},

		// special 4-channel formats
		{4, 1, 1},
		{4, 1, 1},
		{4, 1, 1},

		// hdr 32-bit formats
		{4, 1, 1},
		{4, 1, 1},

		// bc formats
		{8, 4, 4},
		{8, 4, 4},
		{8, 4, 4},
		{8, 4, 4},
		{16, 4, 4},
		{16, 4, 4},
		{16, 4, 4},
		{16, 4, 4},
		{8, 4, 4},
		{8, 4, 4},
		{16, 4, 4},
		{16, 4, 4},
		{16, 4, 4},
		{16, 4, 4},
		{16, 4, 4},
		{16, 4, 4},

		// etc formats
		{8, 4, 4},
		{8, 4, 4},
		{8, 4, 4},
		{8, 4, 4},
		{16, 4, 4},
		{16, 4, 4},
		{8, 4, 4},
		{8, 4, 4},
		{16, 4, 4},
		{16, 4, 4},

		// astc formats
		{16, 4, 4},
		{16, 4, 4},
		{16, 5, 4},
		{16, 5, 4},
		{16, 5, 5},
		{16, 5, 5},
		{16, 6, 5},
		{16, 6, 5},
		{16, 6, 6},
		{16, 6, 6},
		{16, 8, 5},
		{16, 8, 5},
		{16, 8, 6},
		{16, 8, 6},
		{16, 8, 8},
		{16, 8, 8},
		{16, 10, 5},
		{16, 10, 5},
		{16, 10, 6},
		{16, 10, 6},
		{16, 10, 8},
		{16, 10, 8},
		{16, 10, 10},
		{16, 10, 10},
		{16, 12, 10},
		{16, 12, 10},
		{16, 12, 12},
		{16, 12, 12},

		// depthstencil formats
		{0, 0, 0},
		{0, 0, 0},
		{0, 0, 0},
		{0, 0, 0},
	};

	assert(format < OPAL_TEXTURE_FORMAT_ENUM_MAX);
	return format_blocks[format];
}

uint32_t opal_formatGetPlaneCount(Opal_TextureFormat format)
{
	if (format == OPAL_TEXTURE_FORMAT_D24_UNORM_S8_UINT || format == OPAL_TEXTURE_FORMAT_D32_SFLOAT_S8_UINT)
		return 2;

	return 1;
}

Opal_TextureFormat opal_formatToPlaneCopyFormat(Opal_TextureFormat format, uint32_t plane)
{
	assert(plane < opal_formatGetPlaneCount(format));

	switch (format)
	{
		case OPAL_TEXTURE_FORMAT_D16_UNORM: return OPAL_TEXTURE_FORMAT_R16_UINT;
		case OPAL_TEXTURE_FORMAT_D32_SFLOAT: return OPAL_TEXTURE_FORMAT_R32_UINT;

		case OPAL_TEXTURE_FORMAT_D24_UNORM_S8_UINT:
		case OPAL_TEXTURE_FORMAT_D32_SFLOAT_S8_UINT:
			return (plane == OPAL_TEXTURE_PLANE_STENCIL) ? OPAL_TEXTURE_FORMAT_R8_UINT : OPAL_TEXTURE_FORMAT_R32_UINT;

		default: return format;
	}
}

#if !defined(OPAL_BACKEND_DIRECTX12)

Opal_Result directx12_opalGetInstanceTable(Opal_InstanceTable *instance_table)
{
	OPAL_UNUSED(instance_table);

	return OPAL_NOT_SUPPORTED;
}

Opal_Result directx12_opalGetDeviceTable(Opal_DeviceTable *device_table)
{
	OPAL_UNUSED(device_table);

	return OPAL_NOT_SUPPORTED;
}

Opal_Result directx12_opalCreateInstance(const Opal_InstanceDesc *desc, Opal_Instance *instance)
{
	OPAL_UNUSED(desc);
	OPAL_UNUSED(instance);

	return OPAL_NOT_SUPPORTED;
}

#endif

#if !defined(OPAL_BACKEND_VULKAN)

Opal_Result vulkan_opalGetInstanceTable(Opal_InstanceTable *instance_table)
{
	OPAL_UNUSED(instance_table);

	return OPAL_NOT_SUPPORTED;
}

Opal_Result vulkan_opalGetDeviceTable(Opal_DeviceTable *device_table)
{
	OPAL_UNUSED(device_table);

	return OPAL_NOT_SUPPORTED;
}

Opal_Result vulkan_opalCreateInstance(const Opal_InstanceDesc *desc, Opal_Instance *instance)
{
	OPAL_UNUSED(desc);
	OPAL_UNUSED(instance);

	return OPAL_NOT_SUPPORTED;
}

#endif

#if !defined(OPAL_BACKEND_METAL)

Opal_Result metal_opalGetInstanceTable(Opal_InstanceTable *instance_table)
{
	OPAL_UNUSED(instance_table);

	return OPAL_NOT_SUPPORTED;
}

Opal_Result metal_opalGetDeviceTable(Opal_DeviceTable *device_table)
{
	OPAL_UNUSED(device_table);

	return OPAL_NOT_SUPPORTED;
}

Opal_Result metal_opalCreateInstance(const Opal_InstanceDesc *desc, Opal_Instance *instance)
{
	OPAL_UNUSED(desc);
	OPAL_UNUSED(instance);

	return OPAL_NOT_SUPPORTED;
}

#endif

#if !defined(OPAL_BACKEND_WEBGPU)

Opal_Result webgpu_opalGetInstanceTable(Opal_InstanceTable *instance_table)
{
	OPAL_UNUSED(instance_table);

	return OPAL_NOT_SUPPORTED;
}

Opal_Result webgpu_opalGetDeviceTable(Opal_DeviceTable *device_table)
{
	OPAL_UNUSED(device_table);

	return OPAL_NOT_SUPPORTED;
}

Opal_Result webgpu_opalCreateInstance(const Opal_InstanceDesc *desc, Opal_Instance *instance)
{
	OPAL_UNUSED(desc);
	OPAL_UNUSED(instance);

	return OPAL_NOT_SUPPORTED;
}

#endif
