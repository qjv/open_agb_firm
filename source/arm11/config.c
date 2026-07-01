/*
 *   This file is part of open_agb_firm
 *   Copyright (C) 2024 profi200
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

#include <stdlib.h>
#include <string.h>
#include "types.h"
#include "arm11/config.h"
#include "arm11/drivers/hid.h"
#include "inih/ini.h"
#include "util.h"
#include "fsutil.h"


#define INI_BUF_SIZE    (4096u)
#define DEFAULT_CONFIG  "[general]\n"             \
                        "backlight=64\n"          \
                        "backlightSteps=5\n"      \
                        "directBoot=false\n"      \
                        "useGbaDb=true\n"         \
                        "useSavesFolder=true\n\n" \
                                                  \
                        "[overlay]\n"             \
                        "showBattery=true\n"      \
                        "showBatteryEstimate=true\n" \
                        "overlayOutline=true\n"   \
                        "showRomName=true\n"      \
                        "showHotkeyFeedback=true\n" \
                        "showBrightnessOsd=true\n" \
                        "showChargeWarning=true\n\n" \
                                                  \
                        "[video]\n"               \
                        "scaler=matrix\n"         \
                        "colorProfile=none\n"     \
                        "contrast=1.0\n"          \
                        "brightness=0.0\n"        \
                        "saturation=1.0\n\n"      \
                                                  \
                        "[audio]\n"               \
                        "audioOut=auto\n"         \
                        "volume=127\n\n"          \
                                                  \
                        "[input]\n"               \
                        "inputRebinds=false\n"    \
                        "circlePadDpad=false\n"   \
                        "circlePadDeadzone=220\n\n" \
                                                  \
                        "[hotkeys]\n"             \
                        "screenshot=none\n"       \
                        "battery=none\n"          \
                        "brightnessUp=none\n"     \
                        "brightnessDown=none\n"   \
                        "backlightOn=none\n"      \
                        "backlightOff=none\n"     \
                        "timePlus12h=none\n"      \
                        "timeMinus12h=none\n"     \
                        "hardAgbRestart=L,R,SELECT,START,TOUCH\n\n" \
                                                  \
                        "[advanced]\n"            \
                        "saveOverride=false\n"    \
                        "colorOverride=false\n"   \
                        "defaultSave=sram_256k"



// Default config.
OafConfig g_oafConfig =
{
	// [general]
	64,    // backlight
	5,     // backlightSteps
	false, // directBoot
	true,  // useGbaDb
	true,  // useSavesFolder

	// [overlay]
	true,  // showBattery
	true,  // showBatteryEstimate
	true,  // overlayOutline
	true,  // showRomName
	true,  // showHotkeyFeedback
	true,  // showBrightnessOsd
	true,  // showChargeWarning

	// [video]
	2,     // scaler
	0,     // colorProfile
	1.f,   // contrast
	0.f,   // brightness
	1.f,   // saturation

	// [audio]
	0,     // Automatic audio output.
	127,   // Control via volume slider.

	// [input]
	false, // inputRebinds
	false, // circlePadDpad
	220,   // circlePadDeadzone
	{      // buttonMaps
		0, // A
		0, // B
		0, // Select
		0, // Start
		0, // Right
		0, // Left
		0, // Up
		0, // Down
		0, // R
		0  // L
	},

	// [hotkeys]
	{
		0, // screenshot
		0, // battery
		0, // brightnessUp
		0, // brightnessDown
		0, // backlightOn
		0, // backlightOff
		0, // timePlus12h
		0, // timeMinus12h
		KEY_L | KEY_R | KEY_SELECT | KEY_START | KEY_TOUCH // hardAgbRestart
	},

	// [game]
	0,     // saveSlot
	255,   // saveType

	// [advanced]
	false, // saveOverride
	false, // colorOverride
	14     // defaultSave
};



static u32 parseButtons(const char *str)
{
	if(str == NULL || *str == '\0') return 0;

	char buf[128];
	buf[sizeof(buf) - 1] = '\0';
	strncpy(buf, str, sizeof(buf) - 1);

	char *bufPtr = buf;
	static const char *const buttonStrLut[32] =
	{
		"A", "B", "SELECT", "START", "RIGHT", "LEFT", "UP", "DOWN",
		"R", "L", "X", "Y", "", "", "ZL", "ZR",
		"HOME", "", "", "", "TOUCH", "", "", "",
		"CS_RIGHT", "CS_LEFT", "CS_UP", "CS_DOWN", "CP_RIGHT", "CP_LEFT", "CP_UP", "CP_DOWN"
	};
	u32 map = 0;
	while(1)
	{
		char *const nextDelimiter = strchr(bufPtr, ',');
		if(nextDelimiter != NULL) *nextDelimiter = '\0';

		unsigned i = 0;
		while(i < 32 && strcmp(buttonStrLut[i], bufPtr) != 0) ++i;
		if(i == 32) break;
		map |= 1u<<i;

		if(nextDelimiter == NULL) break;

		bufPtr = nextDelimiter + 1; // Skip delimiter.
	}

	// Empty strings will match the entry for bit 12.
	return map & ~(1u<<12);
}

static int cfgIniCallback(void *user, const char *section, const char *name, const char *value)
{
	OafConfig *const config = (OafConfig*)user;

	if(strcmp(section, "general") == 0)
	{
		if(strcmp(name, "backlight") == 0)
			config->backlight = (u8)strtoul(value, NULL, 10);
		else if(strcmp(name, "backlightSteps") == 0)
			config->backlightSteps = (u8)strtoul(value, NULL, 10);
		else if(strcmp(name, "directBoot") == 0)
			config->directBoot = (strcmp(value, "false") == 0 ? false : true);
		else if(strcmp(name, "useGbaDb") == 0)
			config->useGbaDb = (strcmp(value, "true") == 0 ? true : false);
		else if(strcmp(name, "useSavesFolder") == 0)
			config->useSavesFolder = (strcmp(value, "true") == 0 ? true : false);
		else if(strcmp(name, "showBattery") == 0)
			config->showBattery = (strcmp(value, "true") == 0 ? true : false);
	}
	else if(strcmp(section, "overlay") == 0)
	{
		if(strcmp(name, "showBattery") == 0)
			config->showBattery = (strcmp(value, "true") == 0 ? true : false);
		else if(strcmp(name, "showBatteryEstimate") == 0)
			config->showBatteryEstimate = (strcmp(value, "true") == 0 ? true : false);
		else if(strcmp(name, "overlayOutline") == 0)
			config->overlayOutline = (strcmp(value, "false") == 0 ? false : true);
		else if(strcmp(name, "showRomName") == 0)
			config->showRomName = (strcmp(value, "false") == 0 ? false : true);
		else if(strcmp(name, "showHotkeyFeedback") == 0)
			config->showHotkeyFeedback = (strcmp(value, "false") == 0 ? false : true);
		else if(strcmp(name, "showBrightnessOsd") == 0)
			config->showBrightnessOsd = (strcmp(value, "false") == 0 ? false : true);
		else if(strcmp(name, "showChargeWarning") == 0)
			config->showChargeWarning = (strcmp(value, "false") == 0 ? false : true);
	}
	else if(strcmp(section, "video") == 0)
	{
		if(strcmp(name, "scaler") == 0)
		{
			if(strcmp(value, "none") == 0)
				config->scaler = 0;
			else if(strcmp(value, "bilinear") == 0)
				config->scaler = 1;
			else if(strcmp(value, "matrix") == 0)
				config->scaler = 2;
		}
		else if(strcmp(name, "colorProfile") == 0)
		{
			if(strcmp(value, "none") == 0)
				config->colorProfile = 0;
			else if(strcmp(value, "gba") == 0)
				config->colorProfile = 1;
			else if(strcmp(value, "gb_micro") == 0)
				config->colorProfile = 2;
			else if(strcmp(value, "gba_sp101") == 0)
				config->colorProfile = 3;
			else if(strcmp(value, "nds") == 0)
				config->colorProfile = 4;
			else if(strcmp(value, "ds_lite") == 0)
				config->colorProfile = 5;
			else if(strcmp(value, "nso") == 0)
				config->colorProfile = 6;
			else if(strcmp(value, "vba") == 0)
				config->colorProfile = 7;
			else if(strcmp(value, "identity") == 0)
				config->colorProfile = 8;
			//else if(strcmp(value, "custom") == 0) // TODO: Implement user provided profile.
			//	config->colorProfile = 9;
		}
		else if(strcmp(name, "contrast") == 0)
			config->contrast = str2float(value);
		else if(strcmp(name, "brightness") == 0)
			config->brightness = str2float(value);
		else if(strcmp(name, "saturation") == 0)
			config->saturation = str2float(value);
	}
	else if(strcmp(section, "audio") == 0)
	{
		if(strcmp(name, "audioOut") == 0)
		{
			if(strcmp(value, "auto") == 0)
				config->audioOut = 0;
			else if(strcmp(value, "speakers") == 0)
				config->audioOut = 1;
			else if(strcmp(value, "headphones") == 0)
				config->audioOut = 2;
		}
		else if(strcmp(name, "volume") == 0)
			config->volume = (s8)strtol(value, NULL, 10);
	}
	else if(strcmp(section, "input") == 0)
	{
		if(strcmp(name, "inputRebinds") == 0)
			config->inputRebinds = (strcmp(value, "true") == 0 ? true : false);
		else if(strcmp(name, "circlePadDpad") == 0)
			config->circlePadDpad = (strcmp(value, "true") == 0 ? true : false);
		else if(strcmp(name, "circlePadDeadzone") == 0)
			config->circlePadDeadzone = (u16)strtoul(value, NULL, 10);
		else
		{
			const u32 button = parseButtons(name) & 0x3FFu; // Only allow GBA buttons.
			if(button != 0)
			{
				// If the config option happens to abuse parseButtons() we will only use the highest bit.
				const u32 shift = 31u - __builtin_clzl(button);
				const u32 map   = parseButtons(value);
				config->buttonMaps[shift] = map;
			}
		}
	}
	else if(strcmp(section, "game") == 0)
	{
		if(strcmp(name, "saveSlot") == 0)
			config->saveSlot = (u8)strtoul(value, NULL, 10);
		if(strcmp(name, "saveType") == 0)
		{
			if(strcmp(value, "eeprom_8k") == 0)
				config->saveType = 0;
			if(strcmp(value, "rom_256m_eeprom_8k") == 0)
				config->saveType = 1;
			if(strcmp(value, "eeprom_64k") == 0)
				config->saveType = 2;
			if(strcmp(value, "rom_256m_eeprom_64k") == 0)
				config->saveType = 3;
			if(strcmp(value, "flash_512k_atmel_rtc") == 0)
				config->saveType = 4;
			if(strcmp(value, "flash_512k_atmel") == 0)
				config->saveType = 5;
			if(strcmp(value, "flash_512k_sst_rtc") == 0)
				config->saveType = 6;
			if(strcmp(value, "flash_512k_sst") == 0)
				config->saveType = 7;
			if(strcmp(value, "flash_512k_panasonic_rtc") == 0)
				config->saveType = 8;
			if(strcmp(value, "flash_512k_panasonic") == 0)
				config->saveType = 9;
			if(strcmp(value, "flash_1m_macronix_rtc") == 0)
				config->saveType = 10;
			if(strcmp(value, "flash_1m_macronix") == 0)
				config->saveType = 11;
			if(strcmp(value, "flash_1m_sanyo_rtc") == 0)
				config->saveType = 12;
			if(strcmp(value, "flash_1m_sanyo") == 0)
				config->saveType = 13;
			if(strcmp(value, "sram_256k") == 0)
				config->saveType = 14;
			if(strcmp(value, "none") == 0)
				config->saveType = 15;
			if(strcmp(value, "auto") == 0)
				config->saveType = 255;
		}
	}
	else if(strcmp(section, "hotkeys") == 0)
	{
		if(strcmp(name, "screenshot") == 0)
			config->hotkeyMaps[OAF_HOTKEY_SCREENSHOT] = parseButtons(value);
		else if(strcmp(name, "battery") == 0)
			config->hotkeyMaps[OAF_HOTKEY_BATTERY] = parseButtons(value);
		else if(strcmp(name, "brightnessUp") == 0)
			config->hotkeyMaps[OAF_HOTKEY_BRIGHTNESS_UP] = parseButtons(value);
		else if(strcmp(name, "brightnessDown") == 0)
			config->hotkeyMaps[OAF_HOTKEY_BRIGHTNESS_DOWN] = parseButtons(value);
		else if(strcmp(name, "backlightOn") == 0)
			config->hotkeyMaps[OAF_HOTKEY_BACKLIGHT_ON] = parseButtons(value);
		else if(strcmp(name, "backlightOff") == 0)
			config->hotkeyMaps[OAF_HOTKEY_BACKLIGHT_OFF] = parseButtons(value);
		else if(strcmp(name, "timePlus12h") == 0)
			config->hotkeyMaps[OAF_HOTKEY_TIME_PLUS_12H] = parseButtons(value);
		else if(strcmp(name, "timeMinus12h") == 0)
			config->hotkeyMaps[OAF_HOTKEY_TIME_MINUS_12H] = parseButtons(value);
		else if(strcmp(name, "hardAgbRestart") == 0)
			config->hotkeyMaps[OAF_HOTKEY_HARD_AGB_RESTART] = parseButtons(value);
	}
	else if(strcmp(section, "advanced") == 0)
	{
		if(strcmp(name, "saveOverride") == 0)
			config->saveOverride = (strcmp(value, "false") == 0 ? false : true);
		if(strcmp(name, "colorOverride") == 0)
			config->colorOverride = (strcmp(value, "false") == 0 ? false : true);
		if(strcmp(name, "defaultSave") == 0)
		{
			if(strcmp(value, "eeprom_8k") == 0)
				config->defaultSave = 0;
			if(strcmp(value, "rom_256m_eeprom_8k") == 0)
				config->defaultSave = 1;
			if(strcmp(value, "eeprom_64k") == 0)
				config->defaultSave = 2;
			if(strcmp(value, "rom_256m_eeprom_64k") == 0)
				config->defaultSave = 3;
			if(strcmp(value, "flash_512k_atmel_rtc") == 0)
				config->defaultSave = 4;
			if(strcmp(value, "flash_512k_atmel") == 0)
				config->defaultSave = 5;
			if(strcmp(value, "flash_512k_sst_rtc") == 0)
				config->defaultSave = 6;
			if(strcmp(value, "flash_512k_sst") == 0)
				config->defaultSave = 7;
			if(strcmp(value, "flash_512k_panasonic_rtc") == 0)
				config->defaultSave = 8;
			if(strcmp(value, "flash_512k_panasonic") == 0)
				config->defaultSave = 9;
			if(strcmp(value, "flash_1m_macronix_rtc") == 0)
				config->defaultSave = 10;
			if(strcmp(value, "flash_1m_macronix") == 0)
				config->defaultSave = 11;
			if(strcmp(value, "flash_1m_sanyo_rtc") == 0)
				config->defaultSave = 12;
			if(strcmp(value, "flash_1m_sanyo") == 0)
				config->defaultSave = 13;
			if(strcmp(value, "sram_256k") == 0)
				config->defaultSave = 14;
			if(strcmp(value, "none") == 0)
				config->defaultSave = 15;
		}
	}
	else return 0; // Error.

	return 1; // 1 is no error? Really?
}

// TODO: Instead of writing a hardcoded string turn default config into a string.
Result parseOafConfig(const char *const path, OafConfig *cfg, const bool newCfgOnError)
{
	char *iniBuf = (char*)calloc(INI_BUF_SIZE, 1);
	if(iniBuf == NULL) return RES_OUT_OF_MEM;

	cfg = (cfg != NULL ? cfg : &g_oafConfig);
	Result res = fsQuickRead(path, iniBuf, INI_BUF_SIZE - 1);
	if(res == RES_OK) ini_parse_string(iniBuf, cfgIniCallback, cfg);
	else if(newCfgOnError)
	{
		const char *const defaultConfig = DEFAULT_CONFIG;
		res = fsQuickWrite(path, defaultConfig, strlen(defaultConfig));
	}

	free(iniBuf);

	return res;
}
