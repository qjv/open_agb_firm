/*
 *   This file is part of open_agb_firm
 *   Copyright (C) 2021 derrek, profi200
 *
 *   This program is free software: you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation, either version 3 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "oaf_error_codes.h"
#include "fs.h"
#include "arm11/open_agb_firm.h"
#include "arm11/config.h"
#include "drivers/gfx.h"
#include "arm11/drivers/codec.h"
#include "arm11/drivers/gpio.h"
#include "arm11/drivers/hid.h"
#include "arm11/drivers/interrupt.h"
#include "arm11/drivers/lgycap.h"
#include "arm11/drivers/lgy11.h"
#include "arm11/drivers/mcu.h"
#include "arm11/console.h"
#include "arm11/power.h"



static void handleLidSleep(void)
{
	Lgy11 *const lgy11 = getLgy11Regs();
	const u16 oldPadSel = lgy11->pad_sel;

	// Override all GBA buttons as unpressed while the lid is closed.
	LGY11_setInputState(0);
	lgy11->pad_sel = oldPadSel | 0x3FFu;

	CODEC_setVolumeOverride(-128);
	CODEC_deinit();
	LGYCAP_stop(LGYCAP_DEV_TOP);
	// Keep GPU/VRAM state intact; full GFX_sleep() is risky in AGB legacy mode.
	GFX_setForceBlack(true, true);
	GFX_powerOffBacklight(GFX_BL_BOTH);
	MCU_setPowerLedPattern(MCU_PWR_LED_SLEEP);

	while(GPIO_read(GPIO_1_SHELL))
		__wfi();

	MCU_setPowerLedPattern(MCU_PWR_LED_AUTO);
	GFX_setForceBlack(false, true);
	GFX_powerOnBacklight(MCU_getSystemModel() != SYS_MODEL_2DS ? GFX_BL_TOP : GFX_BL_BOT);
	LGYCAP_start(LGYCAP_DEV_TOP);
	CODEC_wakeup();
	CODEC_setAudioOutput(g_oafConfig.audioOut);
	CODEC_setVolumeOverride(g_oafConfig.volume);
	LGY11_setInputState(0);
	lgy11->pad_sel = oldPadSel;

	REG_HID_PADCNT = 0;
	lgy11->sleep |= BIT(0);
}

int main(void)
{
	Result res = oafParseConfigEarly();
	GFX_init(GFX_BGR8, GFX_BGR565, GFX_TOP_2D);
	changeBacklight(0); // Apply backlight config.
	consoleInit(GFX_LCD_BOT, NULL);
	//CODEC_init();

	if(res == RES_OK)
	{
		OafAction action;
		do
		{
			action = OAF_ACTION_NONE;
			res = oafInitAndRun();
			if(res != RES_OK) break;

			while(action == OAF_ACTION_NONE)
			{
				hidScanInput();
				const u32 extraKeys = hidGetExtraKeys(KEY_SHELL);
				if(extraKeys & (KEY_POWER_HELD | KEY_POWER)) break;
				if((extraKeys & KEY_SHELL) || GPIO_read(GPIO_1_SHELL)) handleLidSleep();

				action = oafUpdate();
			}

			oafFinish();
		} while(action == OAF_ACTION_HARD_AGB_RESTART);

		if(action == OAF_ACTION_REBOOT) power_reboot();
	}
	if(res != RES_OK) printErrorWaitInput(res, 0);

	CODEC_deinit();
	GFX_deinit();
	fUnmount(FS_DRIVE_SDMC); // TODO: Move elsewhere. __systemDeinit() already calls it.

	power_off();

	return 0;
}
