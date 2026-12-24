/*
 * SPDX-License-Identifier: MIT
 * ZephCore - Sensor
 *
 * The sensor role's entry point: the application layer over SensorMesh (where
 * upstream simple_sensor has its MyMesh), and the ServerRole that hands it to
 * the shared server code (server_main_common.cpp). The alert rules, recorded
 * series and read interval are configured over the CLI and kept in
 * <base>/sensor (helpers/sensors/SensorRules.h).
 */

#include "server_main_common.h"
#include <app/SensorMesh.h>
#include <helpers/sensors/SensorRules.h>
#include <adapters/datastore/ZephyrFsUtil.h>

#include <stdio.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(zephcore_sensor_app, CONFIG_ZEPHCORE_MAIN_LOG_LEVEL);

#ifdef ZEPHCORE_LORA
class MyMesh : public SensorMesh {
public:
	MyMesh(mesh::MainBoard &board, mesh::Radio &radio, mesh::MillisecondClock &ms, mesh::RNG &rng,
	       mesh::RTCClock &rtc, mesh::MeshTables &tables)
		: SensorMesh(board, radio, ms, rng, rtc, tables)
	{
	}

	void begin(RepeaterDataStore *store)
	{
		SensorMesh::begin(store);
		snprintf(cfg_path, sizeof(cfg_path), "%s/sensor", store->getBasePath());
		uint8_t blob[SENSOR_RULES_BLOB_MAX];
		size_t len = 0;
		if (zephcore_fs_read_file(cfg_path, blob, sizeof(blob), &len) && !cfg.load(blob, len)) {
			LOG_WRN("%s unreadable, using the defaults", cfg_path);
		}
		applyConfig();
	}

protected:
	SensorRules cfg;
	Trigger triggers[SENSOR_MAX_RULES];
	float pool[SENSOR_SERIES_SLOTS];
	TimeSeriesData series[SENSOR_MAX_SERIES];
	char cfg_path[48];

	/* Rebuilds the series (their readings start over) and drops queued alerts. */
	void applyConfig()
	{
		for (auto &t : triggers) {
			alertIf(false, t, LOW_PRI_ALERT, "");
		}
		setReadInterval(cfg.read_interval_secs);
		int ofs = 0;
		for (int i = 0; i < cfg.num_series; i++) {
			const SensorSeriesCfg &s = cfg.series[i];
			series[i] = TimeSeriesData(&pool[ofs], s.slots, s.interval_secs);
			ofs += s.slots;
		}
	}

	void saveConfig()
	{
		uint8_t blob[SENSOR_RULES_BLOB_MAX];
		size_t len = cfg.save(blob, sizeof(blob));
		if (len == 0 || !zephcore_fs_atomic_replace(cfg_path, blob, len, "sensor")) {
			LOG_ERR("%s not saved", cfg_path);
		}
	}

	void onSensorDataRead() override
	{
		float v;
		for (int i = 0; i < cfg.num_series; i++) {
			if (findTelemValueIf(cfg.series[i].channel, cfg.series[i].lpp_type, v)) {
				series[i].recordData(getRTCClock(), v);
			}
		}
		for (int i = 0; i < cfg.num_rules; i++) {
			const SensorRule &r = cfg.rules[i];
			bool have = findTelemValueIf(r.channel, r.lpp_type, v);
			alertIf(cfg.update(i, have, v), triggers[i], r.high_pri ? HIGH_PRI_ALERT : LOW_PRI_ALERT,
				r.text);
		}
	}

	int querySeriesData(uint32_t start_secs_ago, uint32_t end_secs_ago, MinMaxAvg dest[],
			    int max_num) override
	{
		int n = 0;
		for (int i = 0; i < cfg.num_series && n < max_num; i++) {
			series[i].calcMinMaxAvg(getRTCClock(), start_secs_ago, end_secs_ago, &dest[n++],
						cfg.series[i].channel, cfg.series[i].lpp_type);
		}
		return n;
	}

	bool handleCustomCommand(uint32_t sender_timestamp, char *command, char *reply) override
	{
		size_t cap = (sender_timestamp == 0 ? CLI_REPLY_SIZE : CLI_REMOTE_REPLY_SIZE) - 3;  /* `xx|` header */
		bool changed;
		if (!cfg.handleCommand(command, reply, cap, &changed)) {
			return false;
		}
		if (changed) {
			applyConfig();
			saveConfig();
		}
		return true;
	}
};

static MyMesh sensor_mesh(zephyr_board, lora_radio, ms_clock, zephyr_rng, rtc_clock, mesh_tables);
#endif

static const ServerRole sensor_role = {
	.name = "Sensor",
	.name_prefix = "Sensor",
#ifdef ZEPHCORE_LORA
	.mesh = &sensor_mesh,
	.callbacks = &sensor_mesh,
	.prefs = sensor_mesh.getNodePrefs(),
	.begin = [](RepeaterDataStore *store) { sensor_mesh.begin(store); },
	.loop = [] { sensor_mesh.loop(); },
	.flush_pending = [] { sensor_mesh.flushPendingWrites(); },
	.handle_command = [](char *command, char *reply) { sensor_mesh.handleCommand(NULL, 0, command, reply); },
	.note_gps_time_sync = [] { sensor_mesh.noteGPSTimeSync(); },
#endif
};

int main(void)
{
	return server_main(sensor_role);
}
