#!/usr/bin/env python3
"""Check board wiring, user-area command surface and sector range limits."""
from pathlib import Path
import re, subprocess, tempfile
board = Path(__file__).resolve().parents[1]
pins = (board / 'include/board.h').read_text()
for i in range(4):
    assert re.search(r'^#define GPIO_SDMMC1_D%d ' % i, pins, re.M), i
driver = (board.parents[3] / 'arch/arm/src/stm32h7/stm32_sdmmc.c').read_text()
assert 'caps |= SDIO_CAPS_4BIT;' in driver and 'BOARD_SDMMC2_4BIT' in pins
src = (board / 'src/stm32_emmc.c').read_text()
assert not re.search(r'\.ioctl\s*=', src)
assert set(re.findall(r'MMC(?:SD)?_CMD(\d+)', src)) <= set('0 1 2 3 6 7 8 9 13 16 17 18 23 24 25'.split())
assert 'SDIO_DMARECVSETUP' in src and 'SDIO_DMASENDSETUP' in src
assert 'geo_writeenabled = true' in src and '.write = emmc_write' in src
assert 'WIDBUS_D8' not in src and 'change_mode(183, 2)' not in src
assert not re.search(r'GPIO_SDMMC1_D[4-7]', src + pins + (board / 'src/stm32_bringup.c').read_text())
assert 'change_mode(183, 1)' in src and 'SDIO_WIDEBUS(g_host, true)' in src
with tempfile.TemporaryDirectory() as work:
    unit = '#include <stdbool.h>\n#include <stdint.h>\n#include <assert.h>\n'
    for name in ['valid_range', 'valid_switch']:
        start = src.index('static bool ' + name + '(')
        unit += src[start:src.index('\n}', start)+2] + '\n'
    unit += """int main(void) {
      assert(valid_range(8000000, 7999999, 1));
      assert(!valid_range(8000000, 7999999, 2));
      assert(!valid_range(8000000, -1, 1));
      assert(!valid_range(8000000, 12, UINT32_MAX));
      for (int i=0;i<256;i++) for (int v=0;v<256;v++)
        assert(valid_switch(i,v)==((i==183 && v==1) || (i==185 && v==1)));
    }"""
    subprocess.run(['cc','-xc','-','-o',work+'/test'],input=unit,text=True,check=True)
    subprocess.run([work+'/test'],check=True)
print('PASS user-area eMMC limits and switch allowlist')
