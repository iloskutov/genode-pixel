/**
 * \brief  Lx_emul support to register Linux kernel framebuffer
 * \author Stefan Kalkowski
 * \date   2021-05-17
 */

/*
 * Copyright (C) 2021 Genode Labs GmbH
 *
 * This file is distributed under the terms of the GNU General Public License
 * version 2.
 */

#ifndef _LX_EMUL__FB_H_
#define _LX_EMUL__FB_H_

#ifdef __cplusplus
extern "C" {
#endif

void lx_emul_framebuffer_ready(void * base, unsigned long size,
                               unsigned xres, unsigned yres);

/* paint captured changes (Genode side), non-zero if the framebuffer changed;
 * 'may_stop': stop capturing when nothing changed, until the wakeup;
 * 'index': the scan-out buffer that is shown next (capture_scanout) */
int lx_emul_framebuffer_capture(int may_stop, unsigned index);

/* framebuffer over capture buffer 'index' (capture_scanout), NULL while the
 * driver's own buffer is shown */
void *lx_emul_framebuffer_scanout_fb(unsigned index);

/* framebuffer (BGRX, unpadded rows) over memory at a device address, NULL
 * on failure, and its release (only while no plane shows it) */
void *lx_emul_framebuffer_import_fb(unsigned long dma_addr, unsigned long size,
                                    unsigned width, unsigned height);
void  lx_emul_framebuffer_import_fb_free(void *fb);

/* dma-buf over memory the driver did not allocate (lx_emul.c) */
struct dma_buf;
struct dma_buf *lx_emul_dma_buf_import(unsigned long dma_addr, unsigned long size);

/* nitpicker's wakeup after 'capture_stopped': resume the update task */
void lx_emul_framebuffer_wakeup(void);

/* switch the display on or off (DPMS) */
void lx_emul_framebuffer_power(bool on);

/* set the panel brightness, percent (1..100) of its normal range */
void lx_emul_framebuffer_brightness(unsigned percent);

#ifdef __cplusplus
}
#endif

#endif /* _LX_EMUL__FB_H_ */
