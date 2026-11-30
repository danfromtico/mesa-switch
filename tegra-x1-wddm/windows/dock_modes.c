/* SPDX-License-Identifier: GPL-2.0-only */
#include "dock.h"

BOOLEAN TgGpuDockSignal(ULONG id,D3DKMDT_VIDEO_SIGNAL_INFO *signal)
{
    const struct tg_dp_mode *m=tg_dp_mode(id);if(!m||!signal)return FALSE;
    ULONG h=m->width+m->h_sync+m->h_back+m->h_front,v=m->height+m->v_sync+m->v_back+m->v_front;
    *signal=(D3DKMDT_VIDEO_SIGNAL_INFO){.VideoStandard=D3DKMDT_VSS_OTHER,
        .TotalSize={h,v},.ActiveSize={m->width,m->height},.VSyncFreq={60,1},
        .HSyncFreq={v*60,1},.PixelRate=(ULONGLONG)m->pixel_khz*1000,
        .AdditionalSignalInfo={.ScanLineOrdering=D3DDDI_VSSLO_PROGRESSIVE}};
    return TRUE;
}
ULONG TgGpuDockSignalMode(const D3DKMDT_VIDEO_SIGNAL_INFO *s)
{
    if(!s)return 0;
    for(ULONG id=1;id<=2;++id) {
        D3DKMDT_VIDEO_SIGNAL_INFO x;TgGpuDockSignal(id,&x);
        if(s->ActiveSize.cx==x.ActiveSize.cx&&s->ActiveSize.cy==x.ActiveSize.cy&&
           s->TotalSize.cx==x.TotalSize.cx&&s->TotalSize.cy==x.TotalSize.cy&&s->PixelRate==x.PixelRate&&
           s->VSyncFreq.Denominator&&s->VSyncFreq.Numerator==60ull*s->VSyncFreq.Denominator&&
           s->AdditionalSignalInfo.ScanLineOrdering==D3DDDI_VSSLO_PROGRESSIVE)return id;
    }return 0;
}

