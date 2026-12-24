"""Compile the actual driver code without a Zephyr/kernel substitute.

Usage: extract_sx126x_helpers.py <0003 patch> <helpers.inc> <lora_radio_zc.c> <zc.inc>
                                 <sx126x_zc.c> <sx126x_zc.inc> <0022 patch> <lbm.inc>
                                 <0023 patch> <serial_esp32_usb.inc> <sx126x_stop.inc>
                                 <0021 patch> <lora_radio_abort.inc> <sx126x_rx_boost.inc>

The chip helpers come from the added lines of patch 0003 and the LoRa Basics
Modem CRC-flag check from patch 0022; the RX enable of the ESP32 USB
Serial/JTAG console from patch 0023; the abort of an operation from patch 0021; the ZephCore operation layer from
lora_radio_zc.c and the SX126x watchdog from sx126x_zc.c, which are copied into
the tree whole.
"""
import re
import sys
from pathlib import Path

HELPERS = ("sx126x_retention_debug_check", "sx126x_apply_heltec_rx_patch", "sx126x_install_retention_list")
STOP = ("sx126x_stop",)
RX_BOOST = ("sx126x_set_rx_boost",)
ABORT = ("lora_radio_op_abort",)
ZC = ("op_is_rx", "zc_reset_rx_busy", "zc_now_stamp", "zc_cad_rx_note", "zc_cad_rx_resolve",
      "lora_radio_zc_rx_reset", "lora_radio_zc_count_dc_restart", "lora_radio_zc_irq_note",
      "zc_bus_allowed", "zc_release_gate", "lora_radio_zc_is_receiving", "lora_radio_zc_dc_restarts",
      "zc_claim", "zc_leave_rx", "zc_release", "zc_cad_run", "lora_radio_zc_irq_other", "zc_cad",
      "lora_radio_zc_cad_probe", "lora_radio_zc_cad_rx_outcome", "zc_tx_watch", "lora_radio_zc_send_async",
      "zc_rx_cancel", "lora_radio_zc_recv_async", "lora_radio_zc_recv_duty_cycle_async")
SX126X_ZC = ("zc_dc_watchdog_ms", "zc_dc_watchdog_handler")
LBM = ("lbm_rx_header_has_crc",)
SERIAL_ESP32_USB = ("serial_esp32_usb_irq_rx_enable",)


def functions(source, names):
    found = []
    for name in names:
        start = re.search(r"^(?:\[\[maybe_unused\]\] )?(?:static )?(?:inline )?\w+ \*?" + name + r"\([^;{]*\{", source, re.M)
        if start is None:
            raise ValueError("Driver function missing: " + name)
        opening = source.index("{", start.start())
        depth = 0
        for end in range(opening, len(source)):
            depth += (source[end] == "{") - (source[end] == "}")
            if depth == 0:
                found.append(source[start.start():end + 1])
                break
        else:
            raise ValueError("Incomplete driver function: " + name)
    return "\n\n".join(found) + "\n"


def extract(patch, names=HELPERS, path="drivers/lora/native/sx126x/sx126x.c"):
    section = patch.split("diff --git a/" + path + " ", 1)[1]
    section = section.split("\ndiff --git ", 1)[0]
    source = "\n".join(line[1:] for line in section.splitlines()
                       if line.startswith(("+", " ")) and not line.startswith("+++"))
    return functions(source, names)


if __name__ == "__main__":
    patch = Path(sys.argv[1]).read_text()
    Path(sys.argv[2]).write_text(extract(patch), encoding="utf-8")
    Path(sys.argv[11]).write_text(extract(patch, STOP), encoding="utf-8")
    Path(sys.argv[14]).write_text(extract(patch, RX_BOOST), encoding="utf-8")
    Path(sys.argv[13]).write_text(extract(Path(sys.argv[12]).read_text(), ABORT,
                                          "drivers/lora/native/common/lora_radio.c"),
                                  encoding="utf-8")
    zc = Path(sys.argv[3]).read_text()
    limits = "".join(line + "\n" for line in zc.splitlines() if line.startswith("#define ZC_TX_"))
    Path(sys.argv[4]).write_text(limits + functions(zc, ZC), encoding="utf-8")
    Path(sys.argv[6]).write_text(functions(Path(sys.argv[5]).read_text(), SX126X_ZC), encoding="utf-8")
    Path(sys.argv[8]).write_text(extract(Path(sys.argv[7]).read_text(), LBM,
                                         "drivers/lora/lora-basics-modem/lbm_common.c"),
                                 encoding="utf-8")
    Path(sys.argv[10]).write_text(extract(Path(sys.argv[9]).read_text(), SERIAL_ESP32_USB,
                                          "drivers/serial/serial_esp32_usb.c"),
                                  encoding="utf-8")
