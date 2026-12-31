# mthCoreH743-v1 fo2 storage

The `fo2` profile uses only SDMMC2 (host slot 0, four-bit memory mode).
`fallout2` opens `/mnt/fallout2` on `/dev/mmcsd0p0`. SDMMC1 is disabled;
eMMC data and saves are not mounted, copied or synchronized.

In an optional dual-controller build, SDMMC2 (host slot 1) remains `/dev/mmcsd0`
with its original microSD partition. Use memory mode, not SDIO
function-interrupt mode. The driver advertises 4-bit capability only with
the board opt-in. The SDMMC1 eMMC is `/dev/emmc0`, writable user area.
Only bounded sector I/O is exposed; no raw ioctl or partition switch.
With both devices enabled, `fallout2 /emmc/fallout2` explicitly selects
the eMMC copy. Keep external CMD/CLK and nRST pull-ups.

Boot compares the last 8 KiB and stable EXT_CSD bytes across bus settings.
The module schematic limits SDMMC1 to DAT0-DAT3. Identification and the
initial EXT_CSD read use one line. All user-area reads use four bits.
Never configure DAT4-DAT7 or issue BUS_WIDTH=2. HS SDR uses PLL1Q/6.

Run `cat /dev/emmcbench` from NSH with microSD unmounted. For each device:
`seq_us` times 128 consecutive 8 KiB reads (1 MiB); `rand_us` is the total
for 128 dispersed 512-byte reads in the first 32 MiB. `check` is an untimed
sample signature, not proof of full-media integrity. Times include the
eMMC driver's aligned staging copy. Empty blocks may be faster
than populated data. Run `python3 tests/emmc_ro.py` from this board folder
on the host for command surface, switch and range checks.
