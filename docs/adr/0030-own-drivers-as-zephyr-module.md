# ADR 0030: ZephCore's own drivers are a Zephyr module

Status: accepted (2027-01-01)

## Context

ZephCore changed the Zephyr tree in two ways: patches on Zephyr's files, and 63 files of our own copied in from
`patches/zephyr-new/` at configure time (LR11xx and LR20xx drivers, the LoRa operation layer of ADR 0016, native Linux
SPI/GPIO, bindings, headers). The copies needed three patches (`0001`, `0007`, parts of `0003` and `0021`) only to enter
Zephyr's CMake and Kconfig, and one of them overwrote an upstream file (`fake_entropy_native_sim.c`), so a change there was
lost silently. Upstream is adding its own LR20xx driver with a binding at the path of ours
(zephyrproject-rtos/zephyr#128352); a copy would have overwritten that too. A Zephyr developer raised the amount of
tree changes as a barrier to reading and helping.

## Decision

- **A file that is ours alone lives in our Zephyr module**: `zephcore/zephyr/module.yml`, with `drivers/`,
  `dts/bindings/` and `include/zephyr/`. west picks it up because `zephcore` is the manifest repository, for every image of
  a build, MCUboot included.
- **A change to a Zephyr file is a patch**, one owner per file, and a generic fix is offered upstream.
- The SX126x stays a patch (`0003`, `0021`): a full copy of the driver would hide the difference and cut us off from
  upstream's fixes (ADR 0005, ADR 0016).

## Consequences

- `0001`, `0007` and the CMakeLists hunks of `0003` and `0021` are gone. `0006` went too: Zephyr sets that default
  itself (`9fa30fc2bfe`). `0008` went the same day: the Linux flash file name is a default option ZephCore registers with
  the simulator.
- The LoRa backend choice is extended from our Kconfig (`drivers/lora/Kconfig`), so LR1110 and LR2021 boards still get
  the native backend.
- Linux nodes use a driver of their own (`zephcore,native-linux-rng`) instead of a replaced upstream file.
- Our module includes private headers of Zephyr's drivers (`lora_radio.h`, `sx126x.h`, `spi_context.h`): they can
  change without notice at a bump.
- When Zephyr gets an LR2021 binding, two bindings for one compatible exist. That fails the build, which is the
  time to choose between the drivers.
