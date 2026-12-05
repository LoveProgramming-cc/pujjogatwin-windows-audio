#pragma once
// Only IRP_MJ_INTERNAL_DEVICE_CONTROL is handled by the GPIO owner.
#define IOCTL_PUJ_AMP_POWER CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
static const GUID PujAmpInterface =
  {0x3250c177,0xffe1,0x42bc,{0xaa,0xc6,0xf9,0xaf,0xfd,0xba,0x19,0x50}};
