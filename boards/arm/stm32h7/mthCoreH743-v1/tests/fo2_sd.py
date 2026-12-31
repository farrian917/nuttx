#!/usr/bin/env python3
"""The fo2 board profile must leave SDMMC1 off and select four-bit SDMMC2."""
from pathlib import Path
import subprocess

board = Path(__file__).resolve().parents[1]
config = (board / 'configs/fo2/defconfig').read_text().splitlines()
assert 'CONFIG_GAMES_FALLOUT2_PATH="/mnt/fallout2"' in config
assert 'CONFIG_STM32_SDMMC2=y' in config
for option in ('STM32_SDMMC1', 'SDMMC2_SDIO_MODE', 'SDMMC2_WIDTH_D1_ONLY'):
    assert f'CONFIG_{option}=y' not in config
pins = (board / 'include/board.h').read_text().splitlines()
i = next(i for i, line in enumerate(pins) if 'define BOARD_SDMMC2_4BIT' in line)
block = '\n'.join(pins[i-1:i+2])
for mode in ([], ['-DCONFIG_SDMMC2_SDIO_MODE']):
    out = subprocess.check_output(['cc', '-E', '-dM', '-DCONFIG_STM32_SDMMC2',
                                   *mode, '-'], input=block+'\n', text=True)
    assert ('BOARD_SDMMC2_4BIT' in out) == (not mode)
print('PASS fo2 microSD profile')
