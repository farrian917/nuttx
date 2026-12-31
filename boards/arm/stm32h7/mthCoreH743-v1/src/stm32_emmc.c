/**
 * @file stm32_emmc.c
 * @brief Read-only SDMMC1 user-area driver for the soldered mcuCore eMMC.
 *
 * SDMMC2 stays with the ordinary NuttX removable-card driver. No partition
 * selection, provisioning, erase, data-write or raw ioctl interface.
 */

#include <nuttx/config.h>
#include <nuttx/arch.h>
#include <nuttx/cache.h>
#include <nuttx/kmalloc.h>
#include <nuttx/fs/fs.h>
#include <nuttx/mutex.h>
#include <nuttx/sdio.h>
#include <arch/board/board.h>
#include <sys/mount.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include "arm_internal.h"
#include "stm32_gpio.h"
#include "stm32_sdmmc.h"
#include "hardware/stm32_sdmmc.h"


#if !defined(CONFIG_STM32_SDMMC_IDMA) || !defined(CONFIG_SDMMC1_SDIO_PULLUP) || defined(CONFIG_SDMMC1_WIDTH_D1_ONLY)
#  error "SDMMC1 eMMC requires IDMA, data pull-ups and wide mode"
#endif

#define EMMC_RCA       (1u << 16)
#define EMMC_CLK       (STM32_SDMMC1_BASE + STM32_SDMMC_CLKCR_OFFSET)
#define EMMC_CHUNK     16
#define EMMC_EVENTS    (SDIOWAIT_TRANSFERDONE | SDIOWAIT_TIMEOUT | SDIOWAIT_ERROR)
#define CHECK(x)       do { int rc_ = (x); if (rc_ < 0) return rc_; } while (0)

static struct sdio_dev_s *g_host;
static uint8_t g_dma[512 * EMMC_CHUNK] aligned_data(32);
static mutex_t g_lock = NXMUTEX_INITIALIZER;
static uint32_t g_sectors;
static bool g_online;

static bool valid_range(uint32_t sectors, int64_t first, uint32_t count)
{
  return first >= 0 && first <= sectors && count <= sectors - first;
}

/* Only volatile BUS_WIDTH and HS_TIMING changes are permitted. */

static bool valid_switch(unsigned int index, unsigned int value)
{
  return (index == 183 && (value == 1 || value == 2)) ||
         (index == 185 && value == 1);
}

static int command(uint32_t cmd, uint32_t arg, uint32_t *out)
{
  uint32_t status = 0;
  int ret = SDIO_SENDCMD(g_host, cmd, arg);
  if (ret == 0)
    {
      ret = SDIO_WAITRESPONSE(g_host, cmd);
    }

  if (ret == 0)
    {
      switch (cmd & MMCSD_RESPONSE_MASK)
        {
          case MMCSD_NO_RESPONSE:
            return 0;
          case MMCSD_R2_RESPONSE:
            ret = SDIO_RECVR2(g_host, cmd, out);
            break;
          case MMCSD_R3_RESPONSE:
            ret = SDIO_RECVR3(g_host, cmd, out);
            break;
          default:
            ret = SDIO_RECVR1(g_host, cmd, &status);
            if (ret == 0 && (status & 0xfff9a080u) != 0)
              {
                ret = -EIO;
              }

            if (out != NULL)
              {
                *out = status;
              }
        }
    }

  if (ret < 0)
    {
      syslog(LOG_ERR, "eMMC CMD%u failed %d R1=%08lx\n",
             (unsigned)(cmd & MMCSD_CMDIDX_MASK), ret, (unsigned long)status);
    }

  return ret;
}

static int ready(void)
{
  uint32_t status;
  for (int i = 0; i < 250; i++)
    {
      CHECK(command(MMCSD_CMD13, EMMC_RCA, &status));
      if ((status & 0x1f00) == 0x900)
        {
          return 0;
        }

      usleep(1000);
    }

  return -ETIMEDOUT;
}

static int change_mode(unsigned int index, unsigned int value)
{
  if (!valid_switch(index, value))
    {
      return -EINVAL;
    }

  CHECK(command(MMCSD_CMD6, (3u << 24) | (index << 16) | (value << 8), NULL));
  usleep(1000);
  return ready();
}

/* CMD23 bounds multi-block reads; no open-ended streams. */

static int receive(uint32_t cmd, uint32_t lba, unsigned int count)
{
  int ret;
  int events;
  size_t len = count * 512;
  if (count == 0 || count > EMMC_CHUNK)
    {
      return -EINVAL;
    }

  CHECK(SDIO_DMAPREFLIGHT(g_host, g_dma, len));
  if (count > 1)
    {
      CHECK(command(MMCSD_CMD23, count, NULL));
    }

  SDIO_BLOCKSETUP(g_host, 512, count);
  SDIO_WAITENABLE(g_host, EMMC_EVENTS, 500);
  ret = SDIO_DMARECVSETUP(g_host, g_dma, len);
  if (ret == 0)
    {
      ret = command(cmd, lba, NULL);
    }

  if (ret == 0)
    {
      events = SDIO_EVENTWAIT(g_host);
      if ((events & EMMC_EVENTS) == SDIOWAIT_TRANSFERDONE)
        {
          up_invalidate_dcache((uintptr_t)g_dma, (uintptr_t)g_dma + len);
          return 0;
        }

      ret = (events & SDIOWAIT_TIMEOUT) ? -ETIMEDOUT : -EIO;
      syslog(LOG_ERR, "eMMC data error %x\n", events);
    }

  SDIO_CANCEL(g_host);
  return ret;
}

static ssize_t emmc_read(struct inode *inode, unsigned char *dest,
                         blkcnt_t first, unsigned int count)
{
  unsigned int done = 0;
  int ret;
  if (!valid_range(g_sectors, first, count))
    {
      return -EINVAL;
    }

  CHECK(nxmutex_lock(&g_lock));
  while (done < count && g_online)
    {
      unsigned int n = count - done;
      if (n > EMMC_CHUNK)
        {
          n = EMMC_CHUNK;
        }

      ret = receive(n == 1 ? MMCSD_CMD17 : MMCSD_CMD18, first + done, n);
      if (ret < 0)
        {
          g_online = false;
          nxmutex_unlock(&g_lock);
          return ret;
        }

      memcpy(dest + done * 512, g_dma, n * 512);
      done += n;
    }

  nxmutex_unlock(&g_lock);
  return done == count ? (ssize_t)done : -EIO;
}

static int emmc_geometry(struct inode *inode, struct geometry *geo)
{
  CHECK(nxmutex_lock(&g_lock));
  memset(geo, 0, sizeof(*geo));
  geo->geo_available = g_online;
  geo->geo_sectorsize = 512;
  geo->geo_nsectors = g_sectors;
  nxmutex_unlock(&g_lock);
  return 0;
}

static const struct block_operations g_ro =
{
  .read = emmc_read,
  .geometry = emmc_geometry
};

/* Compare the same 8 KiB at each bus setting, including the last LBA. */

static int verify_bus(unsigned int width, unsigned int mhz, uint8_t *ref)
{
  CHECK(receive(MMCSD_CMD18, g_sectors - EMMC_CHUNK, EMMC_CHUNK));
  if (width == 1)
    {
      memcpy(ref, g_dma, sizeof(g_dma));
    }
  else if (memcmp(ref, g_dma, sizeof(g_dma)) != 0)
    {
      return -EILSEQ;
    }

  CHECK(receive(MMC_CMD8, 0, 1));
  if (memcmp(&g_sectors, g_dma + 212, 4) != 0 ||
      memcmp(ref + sizeof(g_dma), g_dma + 192, 24) != 0)
    {
      return -EILSEQ;
    }

  syslog(LOG_INFO, "eMMC %u-bit %u MHz IDMA OK CLKCR=%08lx\n",
         width, mhz, (unsigned long)getreg32(EMMC_CLK));
  return 0;
}

static int probe(uint8_t *ref)
{
  uint32_t cid[4];
  uint32_t csd[4];
  uint32_t ocr = 0;
  uint8_t types;
  unsigned int width = 4;
  unsigned int idle = 0;
  int ret;
  static const uint32_t upper[4] =
  {
    GPIO_SDMMC1_D4, GPIO_SDMMC1_D5, GPIO_SDMMC1_D6, GPIO_SDMMC1_D7
  };
  g_host = sdio_initialize(0);
  if (g_host == NULL)
    {
      return -ENODEV;
    }

  CHECK(SDIO_ATTACH(g_host));
  SDIO_CLOCK(g_host, CLOCK_IDMODE);
  stm32_configgpio(GPIO_SDMMC1_CMD | GPIO_OPENDRAIN);
  stm32_configgpio(GPIO_SDMMC1_D4 | GPIO_PULLUP);
  stm32_configgpio(GPIO_SDMMC1_D5 | GPIO_PULLUP);
  stm32_configgpio(GPIO_SDMMC1_D6 | GPIO_PULLUP);
  stm32_configgpio(GPIO_SDMMC1_D7 | GPIO_PULLUP);
  usleep(5000);
  CHECK(command(MMCSD_CMD0, 0, NULL));
  for (int i = 0; i < 500 && !(ocr & 0x80000000u); i++)
    {
      usleep(2000);
      CHECK(command(MMC_CMD1, 0x40ff8000u, &ocr));
    }

  if ((ocr & 0xe0000000u) != 0xc0000000u)
    {
      return -ENODEV;
    }

  CHECK(command(MMCSD_CMD2, 0, cid));
  CHECK(command(MMC_CMD3, EMMC_RCA, NULL));
  stm32_configgpio(GPIO_SDMMC1_CMD);
  CHECK(command(MMCSD_CMD9, EMMC_RCA, csd));
  syslog(LOG_INFO, "eMMC CID %08lx %08lx CSD %08lx OCR %08lx\n",
         (unsigned long)cid[0], (unsigned long)cid[1],
         (unsigned long)csd[0], (unsigned long)ocr);
  CHECK(command(MMCSD_CMD7S, EMMC_RCA, NULL));
  CHECK(ready());
  SDIO_CLOCK(g_host, CLOCK_MMC_TRANSFER);
  CHECK(command(MMCSD_CMD16, 512, NULL));
  CHECK(receive(MMC_CMD8, 0, 1));
  memcpy(&g_sectors, g_dma + 212, 4);
  types = g_dma[196];
  memcpy(ref + sizeof(g_dma), g_dma + 192, 24);
  syslog(LOG_INFO, "eMMC rev=%u types=%02x sectors=%lu part=%02x\n",
         g_dma[192], types, (unsigned long)g_sectors, g_dma[179]);
  if (g_sectors < EMMC_CHUNK || (g_dma[179] & 7) != 0 || g_dma[192] < 2)
    {
      return -ENODEV;
    }

  CHECK(verify_bus(1, 24, ref));
  CHECK(change_mode(183, 1));
  SDIO_WIDEBUS(g_host, true);
  CHECK(verify_bus(4, 24, ref));
  /* A stuck data lane can read all zeroes including the lane CRC.
   * Check idle levels as weakly pulled inputs before widening the bus.
   */

  for (int i = 0; i < 4; i++)
    {
      stm32_configgpio((upper[i] & (GPIO_PORT_MASK | GPIO_PIN_MASK)) |
                       GPIO_INPUT | GPIO_PULLUP);
    }

  usleep(2000);
  for (int i = 0; i < 4; i++)
    {
      if (stm32_gpioread(upper[i]))
        {
          idle |= 1u << (4 + i);
        }
    }

  syslog(LOG_INFO, "eMMC DAT7:4 idle=%02x (expect f0)\n", idle);
  if (idle == 0xf0)
    {
      for (int i = 0; i < 4; i++)
        {
          stm32_configgpio(upper[i] | GPIO_PULLUP);
        }

      modifyreg32(EMMC_CLK, STM32_SDMMC_CLKCR_CLKDIV_MASK, 20);
      CHECK(change_mode(183, 2));
      modifyreg32(EMMC_CLK, STM32_SDMMC_CLKCR_WIDBUS_MASK,
                  STM32_SDMMC_CLKCR_WIDBUS_D8);
      ret = verify_bus(8, 6, ref);
      if (ret == 0)
        {
          modifyreg32(EMMC_CLK, STM32_SDMMC_CLKCR_CLKDIV_MASK, 5);
          ret = verify_bus(8, 24, ref);
        }

      if (ret == 0)
        {
          width = 8;
        }
      else
        {
          syslog(LOG_ERR, "eMMC x8 rejected: %d; retry x4\n", ret);
          modifyreg32(EMMC_CLK, STM32_SDMMC_CLKCR_CLKDIV_MASK, 20);
          CHECK(ready());
          CHECK(change_mode(183, 1));
          SDIO_WIDEBUS(g_host, true);
          modifyreg32(EMMC_CLK, STM32_SDMMC_CLKCR_CLKDIV_MASK, 5);
          CHECK(verify_bus(4, 24, ref));
        }
    }

  if (types & 2)
    {
      CHECK(change_mode(185, 1));
      modifyreg32(EMMC_CLK, STM32_SDMMC_CLKCR_CLKDIV_MASK, 3);
      ret = verify_bus(width, 40, ref);
      if (ret < 0)
        {
          modifyreg32(EMMC_CLK, STM32_SDMMC_CLKCR_CLKDIV_MASK, 5);
          CHECK(ready());
          CHECK(verify_bus(width, 24, ref));
        }
    }

  return 0;
}

/* Explicit NSH test: cat /dev/emmcbench. The same offsets and sizes are
 * used on both devices. Never read beyond the smaller user area.
 */

static uint32_t usec(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000;
}

static int measure(struct inode *node, uint8_t *buf, uint32_t *times,
                   uint32_t *signature)
{
  struct geometry geo;
  const struct block_operations *ops = node->u.i_bops;
  CHECK(ops->geometry(node, &geo));
  if (!geo.geo_available || geo.geo_sectorsize != 512 ||
      geo.geo_nsectors < 65536)
    {
      return -EINVAL;
    }

  /* Independent of the timed samples: compare selected bytes across
   * controller modes without printing any card contents.
   */

  *signature = 2166136261u;
  for (unsigned int i = 0; i < 8; i++)
    {
      if (ops->read(node, buf, i * 8192, EMMC_CHUNK) != EMMC_CHUNK)
        {
          return -EIO;
        }

      for (unsigned int j = 0; j < sizeof(g_dma); j++)
        {
          *signature = (*signature ^ buf[j]) * 16777619u;
        }
    }

  for (int mode = 0; mode < 2; mode++)
    {
      unsigned int n = mode ? 1 : EMMC_CHUNK;
      uint32_t start = usec();
      for (unsigned int i = 0; i < 128; i++)
        {
          uint32_t offset = mode ? (i * 4051u + 17) % 65536 : 4096 + i * n;
          if (ops->read(node, buf, offset, n) != (ssize_t)n)
            {
              return -EIO;
            }
        }

      times[mode] = usec() - start;
    }

  return 0;
}

static ssize_t bench_read(struct file *filep, char *buf, size_t len)
{
  static const char *const paths[] = {"/dev/emmc0", "/dev/mmcsd0"};
  struct inode *node;
  uint32_t times[2] = {0};
  uint32_t signature;
  off_t index = filep->f_pos;
  int ret;
  if (index >= 2 || len == 0)
    {
      return 0;
    }

  if (index < 0 || len < 80)
    {
      return -EINVAL;
    }

  CHECK(open_blockdriver(paths[index], MS_RDONLY, &node));
  uint8_t *tmp = kmm_memalign(32, sizeof(g_dma));
  ret = tmp == NULL ? -ENOMEM : measure(node, tmp, times, &signature);
  if (tmp != NULL)
    {
      kmm_free(tmp);
    }
  close_blockdriver(node);
  if (ret < 0)
    {
      return ret;
    }

  filep->f_pos++;
  return snprintf(buf, len, "%s seq_us=%lu rand_us=%lu check=%08lx\n",
                  paths[index], (unsigned long)times[0],
                  (unsigned long)times[1], (unsigned long)signature);
}

static const struct file_operations g_bench =
{
  .read = bench_read
};

int stm32_emmc_initialize(void)
{
  uint8_t *ref = kmm_malloc(sizeof(g_dma) + 24);
  int ret;
  if (ref == NULL)
    {
      return -ENOMEM;
    }

  ret = probe(ref);
  kmm_free(ref);
  if (ret < 0)
    {
      return ret;
    }

  g_online = true;
  CHECK(register_blockdriver("/dev/emmc0", &g_ro, 0444, NULL));
  return register_driver("/dev/emmcbench", &g_bench, 0444, NULL);
}
