#pragma once

#include <opal.h>

#define OPAL_UNUSED(x) do { (void)(x); } while(0)

typedef struct Opal_FormatBlock_t
{
	uint32_t size;
	uint32_t width;
	uint32_t height;
} Opal_FormatBlock;

uint32_t opal_evaluateDevice(const Opal_DeviceInfo *info, Opal_DeviceHint hint);
Opal_FormatBlock opal_formatGetBlock(Opal_TextureFormat format);
uint32_t opal_formatGetPlaneCount(Opal_TextureFormat format);
Opal_TextureFormat opal_formatToPlaneCopyFormat(Opal_TextureFormat format, uint32_t plane);

Opal_Result directx12_opalGetInstanceTable(Opal_InstanceTable *instance_table);
Opal_Result directx12_opalGetDeviceTable(Opal_DeviceTable *device_table);
Opal_Result directx12_opalCreateInstance(const Opal_InstanceDesc *desc, Opal_Instance *instance);

Opal_Result vulkan_opalGetInstanceTable(Opal_InstanceTable *instance_table);
Opal_Result vulkan_opalGetDeviceTable(Opal_DeviceTable *device_table);
Opal_Result vulkan_opalCreateInstance(const Opal_InstanceDesc *desc, Opal_Instance *instance);

Opal_Result metal_opalGetInstanceTable(Opal_InstanceTable *instance_table);
Opal_Result metal_opalGetDeviceTable(Opal_DeviceTable *device_table);
Opal_Result metal_opalCreateInstance(const Opal_InstanceDesc *desc, Opal_Instance *instance);

Opal_Result webgpu_opalGetInstanceTable(Opal_InstanceTable *instance_table);
Opal_Result webgpu_opalGetDeviceTable(Opal_DeviceTable *device_table);
Opal_Result webgpu_opalCreateInstance(const Opal_InstanceDesc *desc, Opal_Instance *instance);

Opal_Result null_opalGetInstanceTable(Opal_InstanceTable *instance_table);
Opal_Result null_opalGetDeviceTable(Opal_DeviceTable *device_table);
Opal_Result null_opalCreateInstance(const Opal_InstanceDesc *desc, Opal_Instance *instance);
