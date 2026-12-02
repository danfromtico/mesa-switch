/* SPDX-License-Identifier: MIT */
#ifndef TG_PANEL_BRIGHTNESS_H
#define TG_PANEL_BRIGHTNESS_H
#include <ntddk.h>
#include <dispmprt.h>
#include "../platform/aula_dsi.h"
typedef struct {
    KMUTEX Gate; // initialized in AddDevice, never cleared by PanelStart
    volatile LONG References;
    struct tg_aula_dsi Dsi;
    BOOLEAN Stopping,Available,RequestedValid;
    UCHAR Requested;
} TG_GPU_BRIGHTNESS;
struct _TG_GPU_ADAPTER;
NTSTATUS TgGpuBrightnessStart(struct _TG_GPU_ADAPTER *);
NTSTATUS TgGpuBrightnessStop(struct _TG_GPU_ADAPTER *);
NTSTATUS TgGpuBrightnessPower(struct _TG_GPU_ADAPTER *,BOOLEAN);
NTSTATUS TgGpuBrightnessQuery(struct _TG_GPU_ADAPTER *,PQUERY_INTERFACE);
#endif
