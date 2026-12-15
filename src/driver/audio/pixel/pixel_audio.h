/*
 * \brief  Interface between the Genode side and the Linux side of pixel_audio
 * \author Ivan Loskutov
 * \date   2026-10-01
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _PIXEL_AUDIO_H_
#define _PIXEL_AUDIO_H_

#ifdef __cplusplus
extern "C" {
#endif

struct pixel_audio_config
{
	int verbose;   /* log every control write */
};

extern struct pixel_audio_config pixel_audio_config;

#ifdef __cplusplus
}
#endif

#endif /* _PIXEL_AUDIO_H_ */
