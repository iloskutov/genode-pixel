/*
 * \brief  Decisions of the display-SysMMU backend that need no hardware
 * \author Ivan Loskutov
 * \date   2026-10-13
 */

/*
 * Copyright (C) 2026 Ivan Loskutov <ivan.loskutov@gmail.com>
 *
 * This file is distributed under the terms of the GNU Affero General Public
 * License version 3.
 */

#ifndef _SRC__DRIVER__PLATFORM__GS201__SYSMMU_POLICY_H_
#define _SRC__DRIVER__PLATFORM__GS201__SYSMMU_POLICY_H_

#include <base/stdint.h>

namespace Sysmmu {
	using namespace Genode;

	class Domain_generations;
	class Fault_brake;
}


/**
 * Which of the domains handed out is the one that may use the page table
 *
 * There is one page table, and each session ('Pd') hands out device
 * addresses from 0x1000 upwards on its own: two sessions with buffers at
 * the same time would map the same device addresses. So at most one domain
 * is live.
 *
 * Each domain gets a generation number. A new domain becomes the live one
 * if the table holds nothing but the reserved ranges when it is created
 * (the first session, or a driver that came back after all buffers of its
 * old session were unmapped); the domain that was live before is dead from
 * then on. A domain created while the table holds buffers is dead from the
 * start and leaves the live one alone.
 *
 * Consequence the backend relies on: a dead domain never owns a mapping.
 */
class Sysmmu::Domain_generations
{
	private:

		unsigned _last = 0;   /* generation handed out last */
		unsigned _live = 0;   /* 0: no domain is live */

	public:

		/**
		 * Register a new domain
		 *
		 * \param table_clean  the table holds the reserved ranges only
		 * \return             generation of the domain, never 0
		 */
		unsigned create(bool table_clean)
		{
			_last++;
			if (table_clean)
				_live = _last;

			return _last;
		}

		bool live(unsigned generation) const
		{
			return generation && generation == _live;
		}
};


/**
 * Brake of a fault interrupt that does not go away
 *
 * The interrupt is level-triggered: if the device keeps reading an
 * unmapped address, it fires again as soon as it is acknowledged. After
 * 'LIMIT' interrupts the caller stops acknowledging (the interrupt stays
 * masked) until 'rearm'. The first 'LOGGED' interrupts are logged in full.
 */
class Sysmmu::Fault_brake
{
	public:

		enum { LOGGED = 8, LIMIT = 1000 };

		enum class Action {
			LOG_AND_ACK,   /* log the fault in full, acknowledge */
			ACK,           /* acknowledge without a log line */
			STOP,          /* say once that it stops, do not acknowledge */
			IGNORE         /* stopped already: nothing */
		};

	private:

		unsigned _count = 0;

	public:

		/**
		 * Count one interrupt and tell what to do with it
		 */
		Action interrupt()
		{
			if (_count >= LIMIT)
				return Action::IGNORE;

			_count++;

			if (_count == LIMIT)  return Action::STOP;
			if (_count <= LOGGED) return Action::LOG_AND_ACK;

			return Action::ACK;
		}

		bool stopped() const { return _count >= LIMIT; }

		unsigned count() const { return _count; }

		void rearm() { _count = 0; }
};

#endif /* _SRC__DRIVER__PLATFORM__GS201__SYSMMU_POLICY_H_ */
