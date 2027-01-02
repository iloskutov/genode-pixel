/*
 * \brief  Genode block service provider C-API with a device block size
 * \author Stefan Kalkowski
 * \author Ivan Loskutov
 * \date   2026-10-28
 *
 * The C-API of Genode announces a device with 512-byte blocks only. This
 * file compiles the C-API from the Genode source tree unchanged and adds a
 * variant of 'genode_block_announce_device' with the block size of the
 * device, derived from the following file:
 *
 *   repos/os/src/lib/genode_c_api/block.cc
 *
 * The C-API announces the service with the first device and denies a session
 * to one that is not attached yet. The units attach one after the other, so
 * they are held back until all units named in the config are there.
 */

/*
 * Copyright (C) 2006-2021 Genode Labs GmbH
 *
 * This file is distributed under the terms of the GNU Affero General Public
 * License version 3, see the file LICENSE.AGPL.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include "block.cc"


struct Unit
{
	Genode::String<32>   name { };
	Block::Session::Info info { };   /* block size 0 until it is attached */
};

static Unit     _units[8];
static unsigned _num_units;


/**
 * Unit 'name', added if it is new, nullptr if there are too many
 */
static Unit *_unit(Genode::String<32> const &name)
{
	for (unsigned i = 0; i < _num_units; i++)
		if (_units[i].name == name)
			return &_units[i];

	if (_num_units == sizeof(_units)/sizeof(_units[0]))
		return nullptr;

	_units[_num_units].name = name;
	return &_units[_num_units++];
}


/**
 * Hold the units back until those that the policies of 'config' name are there
 */
void genode_block_await_units(Genode::Node const &config)
{
	config.for_each_sub_node([&] (Genode::Node const &policy) {
		if (policy.has_attribute("device"))
			_unit(policy.attribute_value("device", Genode::String<32>())); });
}


extern "C" void
genode_block_announce_device_with_block_size(const char *       name,
                                             unsigned long long blocks,
                                             unsigned           block_size_log2)
{
	if (!_block_root)
		return;

	Unit * const unit = _unit(name);
	if (!unit) {
		error("no slot left for unit ", name);
		return;
	}

	/* writeable, as by 'genode_block_announce_device' */
	unit->info = { 1UL << block_size_log2, blocks, uint8_t(block_size_log2), true };

	for (unsigned i = 0; i < _num_units; i++)
		if (!_units[i].info.block_size)
			return;

	static unsigned announced;
	for (; announced < _num_units; announced++)
		_block_root->announce_device(_units[announced].name.string(),
		                             _units[announced].info);
}
