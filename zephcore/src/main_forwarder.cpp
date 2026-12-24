/*
 * SPDX-License-Identifier: MIT
 * ZephCore - Forwarder
 *
 * The forwarder role's entry point: two radios (lora0 = side a, lora1 =
 * side b), one node identity, and the ServerRole that hands both sides to
 * the shared server code (server_main_common.cpp).
 */

#include "server_main_common.h"
#include <app/ForwarderMesh.h>

static RepeaterShared forwarder_shared;
static StaticPoolPacketManager forwarder_packets_a, forwarder_packets_b;
static ForwarderMesh forwarder_mesh(zephyr_board, lora_radio, lora_radio_b, ms_clock, zephyr_rng, rtc_clock,
				    mesh_tables, forwarder_shared, forwarder_packets_a, forwarder_packets_b);

static const ServerRole forwarder_role = {
	.name = "Forwarder",
	.name_prefix = "Forwarder",
	.mesh = &forwarder_mesh.side(forwarder::SIDE_A),
	.callbacks = &forwarder_mesh.side(forwarder::SIDE_A),
	.prefs = forwarder_mesh.side(forwarder::SIDE_A).getNodePrefs(),
	.begin = [](RepeaterDataStore *store) { forwarder_mesh.begin(store); },
	.loop = [] { forwarder_mesh.loop(); },
	.flush_pending = [] { forwarder_mesh.flushPendingWrites(); },
	.handle_command = [](char *command, char *reply) {
		forwarder_mesh.side(forwarder::SIDE_A).handleCommand(0, command, reply);
	},
	.note_gps_time_sync = [] { forwarder_mesh.side(forwarder::SIDE_A).noteGPSTimeSync(); },
	.mesh_b = &forwarder_mesh.side(forwarder::SIDE_B),
	.callbacks_b = &forwarder_mesh.side(forwarder::SIDE_B),
	.prefs_b = forwarder_mesh.side(forwarder::SIDE_B).getNodePrefs(),
};

int main(void)
{
	return server_main(forwarder_role);
}
