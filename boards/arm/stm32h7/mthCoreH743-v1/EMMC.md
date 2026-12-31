# mthCoreH743-v1 fo2 storage

In the dual-controller profile, SDMMC2 (host slot 1) remains `/dev/mmcsd0`
with its original microSD partition and save paths. Use memory mode, not SDIO
function-interrupt mode. The driver advertises 4-bit capability only with
the board opt-in. The SDMMC1 eMMC is `/dev/emmc0`, read-only user area.
There is no write, raw ioctl, partition switch or format path. No eMMC data
is mounted or used by the game. Keep external CMD/CLK and nRST pull-ups.

Boot compares the last 8 KiB and stable EXT_CSD bytes across bus settings.
The upper lanes must idle high with weak pulls before an 8-bit attempt.
Expected mask f0. A b0 result means PC6/DAT6 reads low; check the schematic,
continuity, and loading before trying x8. A low lane can cause wrong reads
with no CRC indication. Do not bypass the check. HS SDR uses PLL1Q/6.

Run `cat /dev/emmcbench` from NSH with microSD unmounted. For each device:
`seq_us` times 128 consecutive 8 KiB reads (1 MiB); `rand_us` is the total
for 128 dispersed 512-byte reads in the first 32 MiB. `check` is an untimed
sample signature, not proof of full-media integrity. Times include the
read-only eMMC driver's aligned staging copy. Empty blocks may be faster
than populated data. Run `python3 tests/emmc_ro.py` from this board folder
on the host for command surface, switch and range checks.
