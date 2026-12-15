/*
 * \brief  Bring-up of the sound card
 * \author Ivan Loskutov
 * \date   2026-10-01
 *
 * The drivers (SPI7, amplifiers, aoc_alsa) are registered by the
 * initcalls, their devices are created here, one stage at a time, and each
 * stage leaves exactly one result line in the log:
 *
 *   pixel_audio: stage <name> ok: ...
 *   pixel_audio: stage <name> FAILED: ... <raw return values>
 *
 * The AoC is started by the AoC driver. Stage "aoc" opens the Aoc session
 * and adds the services it grants (aoc_client.c), the stages of the sound
 * card (card, mixer, play) are in card.c, the amplifier probe in amp.c.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <lx_emul.h>
#include <lx_user/init.h>

#include <linux/delay.h>
#include <linux/kthread.h>

#include "aoc_client.h"

#define LOG(fmt, ...) printk("pixel_audio: " fmt "\n", ##__VA_ARGS__)

enum { WATCH_PERIOD_MS = 5000 };


/***********
 ** State **
 ***********/

/* what is in progress, reported by the watcher if it does not advance */
static char const * volatile _step = "initcalls";
static bool volatile         _finished;


char const *pixel_audio_current_step(void) { return _step; }
void pixel_audio_set_step(char const *step) { _step = step; }


/*************
 ** Watcher **
 *************/

/*
 * Several waits of the vendor code have no timeout (the session request
 * waits for the AoC driver, the sound card's probe for the AoC's replies).
 * A step that hangs would leave a silent log, so a second thread reports a
 * step that does not advance.
 */
static int watch_thread(void *arg)
{
	char const *last  = NULL;
	unsigned    stuck = 0;

	while (!_finished) {

		msleep(WATCH_PERIOD_MS);

		if (_finished)
			break;

		if (_step != last) {
			last  = _step;
			stuck = 0;
			continue;
		}

		stuck += WATCH_PERIOD_MS;

		LOG("still in step \"%s\" for at least %u ms", last, stuck);
	}
	return 0;
}


/**************
 ** Bring-up **
 **************/

static int bringup_thread(void *arg)
{
	static struct {
		char const *name;
		int (*fn)(void);
	} const stages[] = {
		{ "aoc",   pixel_audio_aoc_start },

		/* sound card (card.c): needs the AoC services */
		{ "card",  pixel_audio_stage_card  },
		{ "mixer", pixel_audio_stage_mixer },
		{ "play",  pixel_audio_stage_play  },
	};

	unsigned i;
	int      rc = 0;

	for (i = 0; i < ARRAY_SIZE(stages); i++) {

		rc = stages[i].fn();
		if (rc)
			break;
	}

	if (rc)
		LOG("bring-up stopped: stage \"%s\" failed (%d)", stages[i].name, rc);
	else
		LOG("bring-up finished");

	_step     = "finished";
	_finished = true;

	return 0;
}


void lx_user_init(void)
{
	kthread_run(watch_thread,   NULL, "pixel_audio_watch");
	kthread_run(bringup_thread, NULL, "pixel_audio_bringup");
}
