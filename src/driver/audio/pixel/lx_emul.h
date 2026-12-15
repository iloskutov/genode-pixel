/*
 * \brief  Linux-side definitions of the pixel_audio driver
 * \author Ivan Loskutov
 * \date   2026-10-01
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _PIXEL_AUDIO__LX_EMUL_H_
#define _PIXEL_AUDIO__LX_EMUL_H_

/* Needed to trace and stop */
#include <lx_emul/debug.h>

/* fix for wait_for_completion_timeout where the __sched include is missing */
#include <linux/sched/debug.h>

/* fix for missing include in linux/dynamic_debug.h */
#include <linux/compiler_attributes.h>

/* fix for missing include in linux/irqdesc.h */
#include <linux/irq.h>

#include <linux/platform_device.h>

#include "pixel_audio.h"


/*
 * Device-tree nodes of the devices that are created by the staged bring-up
 * (lx_user.c) instead of the initial population of the platform bus
 */
#define PIXEL_AUDIO_DT_SPI7   "/spi@10960000"   /* controller of the amplifiers */
#define PIXEL_AUDIO_DT_SOUND  "/sound-aoc"      /* aoc_alsa machine driver */


/* lx_emul.c */

/**
 * Create the platform device of a held-back device-tree node
 *
 * The matching driver is registered already, so the probe runs before the
 * function returns. Returns NULL if the node is missing or disabled.
 */
struct platform_device *pixel_audio_create_device(char const *path);

/* lx_user.c */

/**
 * Name of the bring-up step that is in progress, for log messages of code
 * that can block without a timeout
 */
char const *pixel_audio_current_step(void);
void        pixel_audio_set_step(char const *step);


/* amp.c */

/**
 * Probe SPI7 and the two CS35L41, log the result line of stage "amp"
 *
 * \return number of amplifiers that completed their probe, negative if the
 *         SPI controller did not probe
 */
int pixel_audio_stage_amp(void);


/* card.c: stages of the sound card, each logs its result line */

int pixel_audio_stage_card(void);
int pixel_audio_stage_mixer(void);
int pixel_audio_stage_play(void);

/* '__register_chrdev' of sound/core/sound.c, keeps ALSA's file operations */
struct file_operations;
int pixel_audio_register_chrdev(unsigned int major, unsigned int baseminor,
                                unsigned int count, const char *name,
                                const struct file_operations *fops);

/* uaccess of a kernel that is its own user: plain copies (lx_emul.c) */
unsigned long pixel_audio_copy_to_user(void *to, const void *from,
                                       unsigned long n);
unsigned long pixel_audio_copy_from_user(void *to, const void *from,
                                         unsigned long n);

#endif /* _PIXEL_AUDIO__LX_EMUL_H_ */
