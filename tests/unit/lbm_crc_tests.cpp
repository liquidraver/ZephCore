#include "test.h"
#include <cstdint>

namespace {
// lbm_rx_header_has_crc() from patch 0022, against a fake RAL that reports the
// received header's CRC flag.
enum ral_status_t { RAL_STATUS_OK, RAL_STATUS_ERROR };
enum ral_lora_pkt_len_modes_t { RAL_LORA_PKT_EXPLICIT, RAL_LORA_PKT_IMPLICIT };
using ral_lora_cr_t = uint8_t;
struct ral_t {
	bool crc_present = true;
	ral_status_t status = RAL_STATUS_OK;
	unsigned reads = 0;
};
struct ralf_t { ral_t ral; };
struct lbm_lora_config_common { ralf_t ralf; };
struct ral_lora_pkt_params_t {
	ral_lora_pkt_len_modes_t header_type = RAL_LORA_PKT_EXPLICIT;
	bool crc_is_on = true;
};
struct lbm_lora_data_common {
	ral_lora_pkt_params_t pkt_params;
	bool gfsk = false;
};

ral_status_t ral_get_lora_rx_pkt_cr_crc(const ral_t *ral, ral_lora_cr_t *cr, bool *crc_present)
{
	++const_cast<ral_t *>(ral)->reads;
	*cr = 0;
	if (ral->status == RAL_STATUS_OK) {
		*crc_present = ral->crc_present;
	}
	return ral->status;
}

#include "lbm_crc.inc"
} // namespace

TEST(lbm_crc_flag, "UNIT-LBM-CRC-001", "CRC on, explicit header: the received CRC flag decides") {
	lbm_lora_config_common config;
	lbm_lora_data_common data;

	CHECK(lbm_rx_header_has_crc(&config, &data));
	config.ralf.ral.crc_present = false;
	CHECK(!lbm_rx_header_has_crc(&config, &data));
	CHECK(config.ralf.ral.reads == 2);
}

TEST(lbm_crc_not_checked, "UNIT-LBM-CRC-002", "GFSK, implicit header and CRC off keep the frame without a read") {
	lbm_lora_config_common config;
	config.ralf.ral.crc_present = false;
	lbm_lora_data_common gfsk, implicit, crc_off;
	gfsk.gfsk = true;
	implicit.pkt_params.header_type = RAL_LORA_PKT_IMPLICIT;
	crc_off.pkt_params.crc_is_on = false;

	CHECK(lbm_rx_header_has_crc(&config, &gfsk));
	CHECK(lbm_rx_header_has_crc(&config, &implicit));
	CHECK(lbm_rx_header_has_crc(&config, &crc_off));
	CHECK(config.ralf.ral.reads == 0);
}

TEST(lbm_crc_read_error, "UNIT-LBM-CRC-003", "A failed flag read keeps the frame") {
	lbm_lora_config_common config;
	lbm_lora_data_common data;
	config.ralf.ral.crc_present = false;
	config.ralf.ral.status = RAL_STATUS_ERROR;

	CHECK(lbm_rx_header_has_crc(&config, &data));
	CHECK(config.ralf.ral.reads == 1);
}
