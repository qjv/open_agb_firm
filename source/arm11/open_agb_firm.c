/*
 *   This file is part of open_agb_firm
 *   Copyright (C) 2024 derrek, profi200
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
#include <stdio.h>
#include "types.h"
#include "util.h"
#include "arm11/fast_rom_padding.h"
#include "oaf_error_codes.h"
#include "fs.h"
#include "arm11/fmt.h"
#include "arm11/drivers/mcu.h"
#include "drivers/gfx.h"
#include "arm11/drivers/hid.h"
#include "fsutil.h"
#include "arm11/open_agb_firm.h"
#include "arm11/filebrowser.h"
#include "arm11/config.h"
#include "arm11/save_type.h"
#include "arm11/patch.h"
#include "arm11/drivers/codec.h"
#include "drivers/lgy_common.h"
#include "arm11/oaf_video.h"
#include "arm11/drivers/lgy11.h"
#include "arm11/console.h"
#include "kernel.h"
#include "kevent.h"


static KHandle g_frameReadyEvent = 0;
static u16 g_gameInputSelect = 0;
static bool g_menuOpen = false;
static u8 g_menuCursor = 0;
static u8 g_confirmAction = 0;
static u8 g_menuPage = 0;
static u8 g_bindingHotkey = 0xFF;
static u8 g_bindingInput = 0xFF;
static u32 g_bindHoldCombo = 0;
static u16 g_bindHoldFrames = 0;
static bool g_topBacklightOn = true;
static u32 g_prevExtendedKeys = 0;
static char g_gameConfigPath[512] = {0};
static char g_guidePath[512] = {0};
static char g_preferredGuideName[256] = {0};
static u32 g_menuDrawRow = 6;
static s32 g_rtcOffsetMinutes = 0;
static bool g_guideOpen = false;
static bool g_guideTouchLock = false;
static char *g_guideText = NULL;
static u32 g_guideScroll = 0;
static u32 g_guideLineCount = 0;
static u32 g_guideFileCount = 0;
static u32 g_guideFileIndex = 0;

#define GUIDE_MAX_SIZE   (32768u)
#define GUIDE_MAX_LINES  (1024u)
#define GUIDE_MAX_FILES  (128u)
#define GUIDE_VIEW_ROWS  (15u)
#define GUIDE_TEXT_COLS  (46u)

typedef struct
{
	char *ptr;
	u8 len;
} GuideLine;

static GuideLine g_guideLines[GUIDE_MAX_LINES];
static char g_guideFiles[GUIDE_MAX_FILES][256];

enum
{
	MENU_PAGE_MAIN = 0,
	MENU_PAGE_GENERAL,
	MENU_PAGE_OVERLAY,
	MENU_PAGE_VIDEO,
	MENU_PAGE_AUDIO,
	MENU_PAGE_INPUT,
	MENU_PAGE_HOTKEYS,
	MENU_PAGE_CLOCK,
	MENU_PAGE_GAME,
	MENU_PAGE_STARTUP
};

enum
{
	CONFIRM_REBOOT = 1,
	CONFIRM_POWER_OFF,
	CONFIRM_INPUT_BIND
};

#define BIND_HOLD_FRAMES   (180u) // ~3 seconds at 60 FPS.

static u8 bcdToInt(const u8 bcd)
{
	return ((bcd >> 4) * 10u) + (bcd & 0x0Fu);
}

static u8 intToBcd(const u8 val)
{
	return ((val / 10u) << 4) | (val % 10u);
}

static bool isLeapYear(const int year)
{
	return (year % 4 == 0) && ((year % 100 != 0) || (year % 400 == 0));
}

static int daysInMonth(const int year, const int month)
{
	static const u8 monthDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	if(month == 2 && isLeapYear(year)) return 29;
	return monthDays[month - 1];
}

static s64 rtcToEpochMinutes(const RtcTimeDate *const td)
{
	const int year = 2000 + bcdToInt(td->year);
	const int mon = bcdToInt(td->mon);
	const int day = bcdToInt(td->day);
	const int hour = bcdToInt(td->hour);
	const int min = bcdToInt(td->min);

	s64 days = 0;
	for(int y = 2000; y < year; y++) days += isLeapYear(y) ? 366 : 365;
	for(int m = 1; m < mon; m++) days += daysInMonth(year, m);
	days += day - 1;

	return ((days * 24 + hour) * 60) + min;
}

static void epochMinutesToRtc(s64 mins, RtcTimeDate *const td, const u8 secBcd)
{
	const s64 minsPerDay = 24 * 60;
	s64 days = mins / minsPerDay;
	s64 dayMins = mins % minsPerDay;
	if(dayMins < 0)
	{
		dayMins += minsPerDay;
		days--;
	}

	int year = 2000;
	while(1)
	{
		const int yearDays = isLeapYear(year) ? 366 : 365;
		if(days < yearDays) break;
		days -= yearDays;
		year++;
	}

	int month = 1;
	while(1)
	{
		const int md = daysInMonth(year, month);
		if(days < md) break;
		days -= md;
		month++;
	}

	const int day = (int)days + 1;
	const int hour = (int)(dayMins / 60);
	const int min = (int)(dayMins % 60);

	td->sec = secBcd;
	td->min = intToBcd((u8)min);
	td->hour = intToBcd((u8)hour);
	td->unused = 0;
	td->day = intToBcd((u8)day);
	td->mon = intToBcd((u8)month);
	td->year = intToBcd((u8)(year - 2000));
}

static bool rtcApplyDeltaMinutes(const s32 deltaMinutes)
{
	RtcTimeDate td;
	if(!MCU_getRtcTimeDate(&td)) return false;

	const s64 mins = rtcToEpochMinutes(&td) + deltaMinutes;
	epochMinutesToRtc(mins, &td, td.sec);
	if(!MCU_setRtcTimeDate(&td)) return false;

	g_rtcOffsetMinutes += deltaMinutes;
	return true;
}

static bool rtcAdjustField(const u8 field, const s8 dir)
{
	RtcTimeDate td;
	if(!MCU_getRtcTimeDate(&td)) return false;
	const s64 before = rtcToEpochMinutes(&td);

	int year = 2000 + bcdToInt(td.year);
	int mon = bcdToInt(td.mon);
	int day = bcdToInt(td.day);
	int hour = bcdToInt(td.hour);
	int min = bcdToInt(td.min);

	switch(field)
	{
		case 0:
			year += dir;
			if(year < 2000) year = 2099;
			else if(year > 2099) year = 2000;
			break;
		case 1:
			mon += dir;
			if(mon < 1)
			{
				mon = 12;
				year = (year == 2000 ? 2099 : year - 1);
			}
			else if(mon > 12)
			{
				mon = 1;
				year = (year == 2099 ? 2000 : year + 1);
			}
			break;
		case 2:
			return rtcApplyDeltaMinutes(dir > 0 ? 1440 : -1440);
		case 3:
			return rtcApplyDeltaMinutes(dir > 0 ? 60 : -60);
		case 4:
			return rtcApplyDeltaMinutes(dir > 0 ? 1 : -1);
		default:
			return false;
	}

	const int maxDay = daysInMonth(year, mon);
	if(day > maxDay) day = maxDay;
	td.year = intToBcd((u8)(year - 2000));
	td.mon = intToBcd((u8)mon);
	td.day = intToBcd((u8)day);
	td.hour = intToBcd((u8)hour);
	td.min = intToBcd((u8)min);
	if(!MCU_setRtcTimeDate(&td)) return false;
	g_rtcOffsetMinutes += (s32)(rtcToEpochMinutes(&td) - before);

	return true;
}

static void rtcRestoreRealTime(void)
{
	if(g_rtcOffsetMinutes == 0) return;
	(void)rtcApplyDeltaMinutes(-g_rtcOffsetMinutes);
	g_rtcOffsetMinutes = 0;
}

bool oafGetDisplayRtcTimeDate(RtcTimeDate *const timeDate)
{
	if(timeDate == NULL) return false;
	if(!MCU_getRtcTimeDate(timeDate)) return false;
	if(g_rtcOffsetMinutes == 0) return true;

	const s64 mins = rtcToEpochMinutes(timeDate) - g_rtcOffsetMinutes;
	epochMinutesToRtc(mins, timeDate, timeDate->sec);
	return true;
}




static u32 fixRomPadding(const u32 romFileSize)
{
	// Pad unused ROM area with 0xFFs (trimmed ROMs).
	// Smallest retail ROM chip is 8 Mbit (1 MiB).
	u32 romSize = nextPow2(romFileSize);
	romSize = (romSize < 0x100000 ? 0x100000 : romSize);
	const uintptr_t romLoc = LGY_ROM_LOC;
	memset((void*)(romLoc + romFileSize), 0xFF, romSize - romFileSize);

	u32 mirroredSize = romSize;
	if(romSize == 0x100000) // 1 MiB.
	{
		// ROM mirroring for Classic NES Series/others with 8 Mbit ROM.
		// The ROM is mirrored exactly 4 times.
		// Thanks to endrift for discovering this.
		mirroredSize = 0x400000; // 4 MiB.
		uintptr_t mirrorLoc = romLoc + romSize;
		do
		{
			memcpy((void*)mirrorLoc, (void*)romLoc, romSize);
			mirrorLoc += romSize;
		} while(mirrorLoc < romLoc + mirroredSize);
	}

	// Fake "open bus" padding.
	if(romSize < LGY_MAX_ROM_SIZE)
		makeOpenBusPaddingFast((u32*)(romLoc + mirroredSize));

	// We don't return the mirrored size because the db hashes are over unmirrored dumps.
	return romSize;
}

static Result loadGbaRom(const char *const path, u32 *const romSizeOut)
{
	FHandle f;
	Result res = fOpen(&f, path, FA_OPEN_EXISTING | FA_READ);
	if(res == RES_OK)
	{
		u32 fileSize = fSize(f);
		if(fileSize > LGY_MAX_ROM_SIZE)
		{
			fileSize = LGY_MAX_ROM_SIZE;
			ee_puts("Warning: ROM file is too big. Expect crashes.");
		}

		u32 read;
		res = fRead(f, (void*)LGY_ROM_LOC, fileSize, &read);
		fClose(f);

		if(read == fileSize) *romSizeOut = fixRomPadding(fileSize);

	}

	return res;
}

void changeBacklight(s16 amount)
{
	u8 min, max;
	if(MCU_getSystemModel() >= 4)
	{
		min = 20;
		max = 142;
	}
	else
	{
		min = 20;
		max = 117;
	}

	s16 newVal = g_oafConfig.backlight + amount;
	newVal = (newVal > max ? max : newVal);
	newVal = (newVal < min ? min : newVal);
	g_oafConfig.backlight = (u8)newVal;

	GFX_setLcdLuminance(newVal);
	if(amount != 0) OAF_videoShowBrightness(g_oafConfig.backlight);
}

static void setGameplayBacklight(const bool on)
{
	const GfxBl lcd = (MCU_getSystemModel() != SYS_MODEL_2DS ? GFX_BL_TOP : GFX_BL_BOT);
#ifndef NDEBUG
	if(lcd == GFX_BL_BOT) return;
#endif
	g_topBacklightOn = on;
	if(on) GFX_powerOnBacklight(lcd);
	else   GFX_powerOffBacklight(lcd);
}

static const char *hotkeyName(const OafHotkeyAction action)
{
	switch(action)
	{
		case OAF_HOTKEY_SCREENSHOT:       return "Screenshot";
		case OAF_HOTKEY_BATTERY:          return "Battery/time";
		case OAF_HOTKEY_BRIGHTNESS_UP:    return "Brightness +";
		case OAF_HOTKEY_BRIGHTNESS_DOWN:  return "Brightness -";
		case OAF_HOTKEY_BACKLIGHT_ON:     return "Backlight on";
		case OAF_HOTKEY_BACKLIGHT_OFF:    return "Backlight off";
		case OAF_HOTKEY_TIME_PLUS_12H:    return "Time +12h";
		case OAF_HOTKEY_TIME_MINUS_12H:   return "Time -12h";
		case OAF_HOTKEY_HARD_AGB_RESTART: return "Hard AGB restart";
		default:                      return "?";
	}
}

static void printCombo(const u32 combo)
{
	if(combo == 0)
	{
		ee_printf("disabled");
		return;
	}

	bool first = true;
	static const struct { u32 key; const char *name; } keys[] =
	{
		{KEY_A, "A"}, {KEY_B, "B"}, {KEY_SELECT, "SEL"}, {KEY_START, "START"},
		{KEY_DRIGHT, "RIGHT"}, {KEY_DLEFT, "LEFT"}, {KEY_DUP, "UP"}, {KEY_DDOWN, "DOWN"},
		{KEY_R, "R"}, {KEY_L, "L"}, {KEY_X, "X"}, {KEY_Y, "Y"},
		{KEY_TOUCH, "TOUCH"}, {KEY_ZL, "ZL"}, {KEY_ZR, "ZR"},
		{OAF_BUTTON_HOME, "HOME"}, {KEY_CSTICK_RIGHT, "CS_RIGHT"}, {KEY_CSTICK_LEFT, "CS_LEFT"},
		{KEY_CSTICK_UP, "CS_UP"}, {KEY_CSTICK_DOWN, "CS_DOWN"},
		{KEY_CPAD_RIGHT, "CP_RIGHT"}, {KEY_CPAD_LEFT, "CP_LEFT"},
		{KEY_CPAD_UP, "CP_UP"}, {KEY_CPAD_DOWN, "CP_DOWN"}
	};

	for(unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
	{
		if((combo & keys[i].key) == 0) continue;
		ee_printf("%s%s", first ? "" : "+", keys[i].name);
		first = false;
	}
}

static void comboToConfigString(char *out, const size_t outSize, const u32 combo)
{
	if(combo == 0)
	{
		snprintf(out, outSize, "none");
		return;
	}

	out[0] = '\0';
	static const struct { u32 key; const char *name; } keys[] =
	{
		{KEY_A, "A"}, {KEY_B, "B"}, {KEY_SELECT, "SELECT"}, {KEY_START, "START"},
		{KEY_DRIGHT, "RIGHT"}, {KEY_DLEFT, "LEFT"}, {KEY_DUP, "UP"}, {KEY_DDOWN, "DOWN"},
		{KEY_R, "R"}, {KEY_L, "L"}, {KEY_X, "X"}, {KEY_Y, "Y"},
		{KEY_TOUCH, "TOUCH"}, {KEY_ZL, "ZL"}, {KEY_ZR, "ZR"},
		{OAF_BUTTON_HOME, "HOME"},
		{KEY_CSTICK_RIGHT, "CS_RIGHT"}, {KEY_CSTICK_LEFT, "CS_LEFT"},
		{KEY_CSTICK_UP, "CS_UP"}, {KEY_CSTICK_DOWN, "CS_DOWN"},
		{KEY_CPAD_RIGHT, "CP_RIGHT"}, {KEY_CPAD_LEFT, "CP_LEFT"},
		{KEY_CPAD_UP, "CP_UP"}, {KEY_CPAD_DOWN, "CP_DOWN"}
	};

	bool first = true;
	for(unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
	{
		if((combo & keys[i].key) == 0) continue;
		snprintf(out + strlen(out), outSize - strlen(out), "%s%s", first ? "" : ",", keys[i].name);
		first = false;
	}
}

static const char *boolString(const bool val)
{
	return val ? "true" : "false";
}

static u32 getExtendedKeysHeld(void)
{
	u32 held = hidKeysHeld();
	if(hidGetExtraKeys(0) & KEY_HOME)
		held |= OAF_BUTTON_HOME;

	const CpadPos *const cpad = hidGetCpadPosPtr();
	const s16 threshold = (g_oafConfig.circlePadDeadzone < 32 ? 32 :
	                      (g_oafConfig.circlePadDeadzone > 1024 ? 1024 : (s16)g_oafConfig.circlePadDeadzone));
	if(cpad->x > threshold)       held |= KEY_CPAD_RIGHT;
	else if(cpad->x < -threshold) held |= KEY_CPAD_LEFT;
	if(cpad->y > threshold)       held |= KEY_CPAD_UP;
	else if(cpad->y < -threshold) held |= KEY_CPAD_DOWN;

	return held;
}

static const char *scalerString(const u8 val)
{
	static const char *const lut[] = {"none", "bilinear", "matrix"};
	return val < 3 ? lut[val] : "matrix";
}

static const char *colorProfileString(const u8 val)
{
	static const char *const lut[] =
	{
		"none", "gba", "gb_micro", "gba_sp101", "nds", "ds_lite", "nso", "vba", "identity"
	};
	return val < 9 ? lut[val] : "none";
}

static const char *audioOutString(const u8 val)
{
	static const char *const lut[] = {"auto", "speakers", "headphones"};
	return val < 3 ? lut[val] : "auto";
}

static const char *inputName(const unsigned i)
{
	static const char *const lut[10] =
	{
		"A", "B", "SELECT", "START", "RIGHT", "LEFT", "UP", "DOWN", "R", "L"
	};
	return i < 10 ? lut[i] : "?";
}

static u32 inputKey(const unsigned i)
{
	static const u32 lut[10] =
	{
		KEY_A, KEY_B, KEY_SELECT, KEY_START, KEY_DRIGHT, KEY_DLEFT, KEY_DUP, KEY_DDOWN, KEY_R, KEY_L
	};
	return i < 10 ? lut[i] : 0;
}

typedef struct
{
	u32 key;
	const char *name;
} InputSource;

static const InputSource g_inputSources[] =
{
	{KEY_TOUCH, "TOUCH"},
	{KEY_X, "X"},
	{KEY_Y, "Y"},
	{KEY_ZL, "ZL"},
	{KEY_ZR, "ZR"},
	{OAF_BUTTON_HOME, "HOME"},
	{KEY_CSTICK_RIGHT, "C-STICK R"},
	{KEY_CSTICK_LEFT, "C-STICK L"},
	{KEY_CSTICK_UP, "C-STICK U"},
	{KEY_CSTICK_DOWN, "C-STICK D"},
	{KEY_CPAD_RIGHT, "C-PAD R"},
	{KEY_CPAD_LEFT, "C-PAD L"},
	{KEY_CPAD_UP, "C-PAD U"},
	{KEY_CPAD_DOWN, "C-PAD D"}
};

static u8 inputSourceCount(void)
{
	return (u8)(sizeof(g_inputSources) / sizeof(g_inputSources[0]));
}

static int inputSourceTarget(const u32 source)
{
	int target = -1;
	for(unsigned i = 0; i < 10; i++)
	{
		if((g_oafConfig.buttonMaps[i] & source) == 0) continue;
		if(target >= 0) return -2;
		target = (int)i;
	}
	return target;
}

static const char *inputSourceTargetName(const u32 source)
{
	const int target = inputSourceTarget(source);
	if(target == -2) return "multi";
	return target >= 0 ? inputName((unsigned)target) : "off";
}

static void clearInputSourceTarget(const u32 source)
{
	for(unsigned i = 0; i < 10; i++)
		g_oafConfig.buttonMaps[i] &= ~source;
}

static void setInputSourceTarget(const u32 source, const int target)
{
	clearInputSourceTarget(source);
	if(target >= 0 && target < 10)
		g_oafConfig.buttonMaps[target] |= source;
}

static void cycleInputSourceTarget(const u32 source, const bool inc)
{
	int target = inputSourceTarget(source);
	if(target < -1) target = -1;
	if(inc) target = (target >= 9 ? -1 : target + 1);
	else    target = (target <= -1 ? 9 : target - 1);
	setInputSourceTarget(source, target);
}

static const char *saveTypeString(const u8 val)
{
	static const char *const lut[] =
	{
		"eeprom_8k", "rom_256m_eeprom_8k", "eeprom_64k", "rom_256m_eeprom_64k",
		"flash_512k_atmel_rtc", "flash_512k_atmel", "flash_512k_sst_rtc",
		"flash_512k_sst", "flash_512k_panasonic_rtc", "flash_512k_panasonic",
		"flash_1m_macronix_rtc", "flash_1m_macronix", "flash_1m_sanyo_rtc",
		"flash_1m_sanyo", "sram_256k", "none"
	};
	return val == 255 ? "auto" : (val < 16 ? lut[val] : "auto");
}

static void formatFixed(char *const out, const u32 outSize, const float val, const u32 decimals)
{
	const u32 scale = (decimals == 1 ? 10 : 100);
	const float scaledFloat = val * (float)scale;
	s32 scaled = (s32)(scaledFloat + (scaledFloat >= 0.f ? 0.5f : -0.5f));
	const bool neg = scaled < 0;
	if(neg) scaled = -scaled;

	const u32 whole = (u32)scaled / scale;
	const u32 frac = (u32)scaled % scale;
	if(decimals == 1) ee_snprintf(out, outSize, "%s%u.%01u", neg ? "-" : "", (unsigned)whole, (unsigned)frac);
	else              ee_snprintf(out, outSize, "%s%u.%02u", neg ? "-" : "", (unsigned)whole, (unsigned)frac);
}

static Result saveGlobalConfig(void)
{
	char input[10][128];
	char hotkeys[OAF_HOTKEY_COUNT][128];
	char contrast[16], brightness[16], saturation[16];
	for(unsigned i = 0; i < 10; i++)
		comboToConfigString(input[i], sizeof(input[i]), g_oafConfig.buttonMaps[i]);
	for(unsigned i = 0; i < OAF_HOTKEY_COUNT; i++)
		comboToConfigString(hotkeys[i], sizeof(hotkeys[i]), g_oafConfig.hotkeyMaps[i]);
	formatFixed(contrast, sizeof(contrast), g_oafConfig.contrast, 2);
	formatFixed(brightness, sizeof(brightness), g_oafConfig.brightness, 2);
	formatFixed(saturation, sizeof(saturation), g_oafConfig.saturation, 2);

	char buf[4096];
	const int len = snprintf(buf, sizeof(buf),
		"[general]\n"
		"backlight=%u\n"
		"backlightSteps=%u\n"
		"directBoot=%s\n"
		"useGbaDb=%s\n"
		"useSavesFolder=%s\n\n"
		"[overlay]\n"
		"showBattery=%s\n"
		"showBatteryEstimate=%s\n"
		"overlayOutline=%s\n"
		"showRomName=%s\n"
		"showHotkeyFeedback=%s\n"
		"showBrightnessOsd=%s\n"
		"showChargeWarning=%s\n\n"
		"[video]\n"
		"scaler=%s\n"
		"colorProfile=%s\n"
		"contrast=%s\n"
		"brightness=%s\n"
		"saturation=%s\n\n"
		"[audio]\n"
		"audioOut=%s\n"
		"volume=%d\n\n"
		"[input]\n"
		"inputRebinds=%s\n"
		"circlePadDpad=%s\n"
		"circlePadDeadzone=%u\n"
		"A=%s\n"
		"B=%s\n"
		"SELECT=%s\n"
		"START=%s\n"
		"RIGHT=%s\n"
		"LEFT=%s\n"
		"UP=%s\n"
		"DOWN=%s\n"
		"R=%s\n"
		"L=%s\n\n"
		"[hotkeys]\n"
		"screenshot=%s\n"
		"battery=%s\n"
		"brightnessUp=%s\n"
		"brightnessDown=%s\n"
		"backlightOn=%s\n"
		"backlightOff=%s\n"
		"timePlus12h=%s\n"
		"timeMinus12h=%s\n"
		"hardAgbRestart=%s\n\n"
		"[advanced]\n"
		"saveOverride=%s\n"
		"colorOverride=%s\n"
		"defaultSave=%s\n",
		g_oafConfig.backlight, g_oafConfig.backlightSteps,
		boolString(g_oafConfig.directBoot), boolString(g_oafConfig.useGbaDb),
		boolString(g_oafConfig.useSavesFolder), boolString(OAF_videoGetBatteryOverlay()),
		boolString(g_oafConfig.showBatteryEstimate), boolString(g_oafConfig.overlayOutline),
		boolString(g_oafConfig.showRomName), boolString(g_oafConfig.showHotkeyFeedback),
		boolString(g_oafConfig.showBrightnessOsd), boolString(g_oafConfig.showChargeWarning),
		scalerString(g_oafConfig.scaler), colorProfileString(g_oafConfig.colorProfile),
		contrast, brightness, saturation,
		audioOutString(g_oafConfig.audioOut), g_oafConfig.volume,
		boolString(g_oafConfig.inputRebinds), boolString(g_oafConfig.circlePadDpad),
		g_oafConfig.circlePadDeadzone,
		input[0], input[1], input[2], input[3], input[4], input[5], input[6], input[7], input[8], input[9],
		hotkeys[OAF_HOTKEY_SCREENSHOT], hotkeys[OAF_HOTKEY_BATTERY],
		hotkeys[OAF_HOTKEY_BRIGHTNESS_UP], hotkeys[OAF_HOTKEY_BRIGHTNESS_DOWN],
		hotkeys[OAF_HOTKEY_BACKLIGHT_ON], hotkeys[OAF_HOTKEY_BACKLIGHT_OFF],
		hotkeys[OAF_HOTKEY_TIME_PLUS_12H], hotkeys[OAF_HOTKEY_TIME_MINUS_12H],
		hotkeys[OAF_HOTKEY_HARD_AGB_RESTART],
		boolString(g_oafConfig.saveOverride), boolString(g_oafConfig.colorOverride),
		saveTypeString(g_oafConfig.defaultSave));

	if(len < 0 || (size_t)len >= sizeof(buf)) return RES_OUT_OF_MEM;
	return fsQuickWrite("config.ini", buf, (u32)len);
}

static Result saveGameConfig(void)
{
	if(g_gameConfigPath[0] == '\0') return RES_FR_NO_PATH;

	static char oldBuf[4096];
	static char buf[4096];
	memset(oldBuf, 0, sizeof(oldBuf));
	memset(buf, 0, sizeof(buf));

	size_t out = 0;
	const Result readRes = fsQuickRead(g_gameConfigPath, oldBuf, sizeof(oldBuf) - 1);
	if(readRes == RES_OK)
	{
		bool skip = false;
		const char *line = oldBuf;
		while(*line != '\0')
		{
			const char *const next = strchr(line, '\n');
			const size_t len = (next != NULL ? (size_t)(next - line) + 1 : strlen(line));
			if(line[0] == '[')
				skip = (strncmp(line, "[game]", 6) == 0);

			if(!skip && out + len < sizeof(buf))
			{
				memcpy(buf + out, line, len);
				out += len;
			}

			if(next == NULL) break;
			line = next + 1;
		}

		while(out > 0 && (buf[out - 1] == '\n' || buf[out - 1] == '\r')) out--;
		if(out + 2 < sizeof(buf))
		{
			buf[out++] = '\n';
			buf[out++] = '\n';
		}
	}
	else if(readRes != RES_FR_NO_FILE) return readRes;

	const int len = snprintf(buf + out, sizeof(buf) - out,
		"[game]\n"
		"saveSlot=%u\n"
		"saveType=%s\n",
		g_oafConfig.saveSlot, saveTypeString(g_oafConfig.saveType));

	if(len < 0 || out + (size_t)len >= sizeof(buf)) return RES_OUT_OF_MEM;
	return fsQuickWrite(g_gameConfigPath, buf, (u32)(out + (size_t)len));
}

static void saveSelectedFolder(const char *const path)
{
	char folder[512];
	safeStrcpy(folder, path, sizeof(folder));
	char *slash = strrchr(folder, '/');
	if(slash != NULL)
	{
		if(slash == folder) slash++;
		*slash = '\0';
		fsQuickWrite("lastdir.txt", folder, strlen(folder) + 1);
	}
}

static void saveFolderPath(const char *const path)
{
	if(path == NULL || *path == '\0') return;
	fsQuickWrite("lastdir.txt", path, strlen(path) + 1);
}

static void unloadGuide(void);

static int guideFileCompare(const void *a, const void *b)
{
	return strcmp((const char*)a, (const char*)b);
}

static bool isGuideFileName(const char *const name)
{
	if(name == NULL || name[0] == '.') return false;

	const size_t len = strlen(name);
	if(len <= 4) return false;

	const char *const ext = name + len - 4;
	return (ext[0] == '.') &&
	       (ext[1] == 't' || ext[1] == 'T') &&
	       (ext[2] == 'x' || ext[2] == 'X') &&
	       (ext[3] == 't' || ext[3] == 'T');
}

static Result scanGuides(void)
{
	unloadGuide();
	g_guideFileCount = 0;
	g_guideFileIndex = 0;
	g_guidePath[0] = '\0';

	FILINFO *const fis = (FILINFO*)malloc(sizeof(FILINFO) * 8);
	if(fis == NULL) return RES_OUT_OF_MEM;

	Result res;
	DHandle dh;
	if((res = fOpenDir(&dh, OAF_GUIDE_DIR)) == RES_OK)
	{
		u32 read;
		do
		{
			if((res = fReadDir(dh, fis, 8, &read)) != RES_OK) break;
			for(u32 i = 0; i < read && g_guideFileCount < GUIDE_MAX_FILES; i++)
			{
				if((fis[i].fattrib & AM_DIR) || !isGuideFileName(fis[i].fname)) continue;
				safeStrcpy(g_guideFiles[g_guideFileCount++], fis[i].fname, sizeof(g_guideFiles[0]));
			}
		} while(read == 8 && g_guideFileCount < GUIDE_MAX_FILES);

		fCloseDir(dh);
	}

	free(fis);

	qsort(g_guideFiles, g_guideFileCount, sizeof(g_guideFiles[0]), guideFileCompare);
	for(u32 i = 0; i < g_guideFileCount; i++)
	{
		if(strcmp(g_guideFiles[i], g_preferredGuideName) == 0)
		{
			g_guideFileIndex = i;
			break;
		}
	}

	if(g_guideFileCount > 0)
		ee_snprintf(g_guidePath, sizeof(g_guidePath), OAF_GUIDE_DIR "/%s", g_guideFiles[g_guideFileIndex]);

	return res;
}

static void updateGuidePathFromIndex(void)
{
	unloadGuide();
	if(g_guideFileCount == 0) g_guidePath[0] = '\0';
	else ee_snprintf(g_guidePath, sizeof(g_guidePath), OAF_GUIDE_DIR "/%s", g_guideFiles[g_guideFileIndex]);
}

static void setPreferredGuideForRom(const char *const romPath)
{
	g_preferredGuideName[0] = '\0';
	if(romPath == NULL || *romPath == '\0') return;

	const char *name = strrchr(romPath, '/');
	name = (name == NULL ? romPath : name + 1);

	char base[256];
	safeStrcpy(base, name, sizeof(base));
	char *dot = strrchr(base, '.');
	if(dot != NULL) strcpy(dot, ".txt");
	else            strcat(base, ".txt");
	safeStrcpy(g_preferredGuideName, base, sizeof(g_preferredGuideName));
}

static void unloadGuide(void)
{
	free(g_guideText);
	g_guideText = NULL;
	g_guideLineCount = 0;
	g_guideScroll = 0;
}

static void addGuideLine(char *const ptr, const u8 len)
{
	if(g_guideLineCount >= GUIDE_MAX_LINES) return;
	g_guideLines[g_guideLineCount].ptr = ptr;
	g_guideLines[g_guideLineCount].len = len;
	g_guideLineCount++;
}

static void indexGuideText(void)
{
	g_guideLineCount = 0;
	if(g_guideText == NULL) return;

	char *line = g_guideText;
	while(*line != '\0' && g_guideLineCount < GUIDE_MAX_LINES)
	{
		char *next = strpbrk(line, "\r\n");
		if(next != NULL)
		{
			*next++ = '\0';
			if(next[-1] == '\r' && *next == '\n') *next++ = '\0';
		}

		const u32 len = strlen(line);
		if(len == 0)
		{
			addGuideLine(line, 0);
		}
		else
		{
			for(u32 off = 0; off < len && g_guideLineCount < GUIDE_MAX_LINES; off += GUIDE_TEXT_COLS)
			{
				const u32 remaining = len - off;
				addGuideLine(line + off, (u8)(remaining > GUIDE_TEXT_COLS ? GUIDE_TEXT_COLS : remaining));
			}
		}

		if(next == NULL) break;
		line = next;
	}
}

static Result loadGuide(void)
{
	if(g_guideText != NULL) return RES_OK;
	if(g_guidePath[0] == '\0') return RES_FR_NO_FILE;

	FHandle f;
	Result res = fOpen(&f, g_guidePath, FA_OPEN_EXISTING | FA_READ);
	if(res != RES_OK) return res;

	u32 size = fSize(f);
	if(size > GUIDE_MAX_SIZE) size = GUIDE_MAX_SIZE;
	g_guideText = (char*)calloc(size + 1, 1);
	if(g_guideText == NULL)
	{
		fClose(f);
		return RES_OUT_OF_MEM;
	}

	u32 read = 0;
	res = fRead(f, g_guideText, size, &read);
	fClose(f);
	if(res != RES_OK)
	{
		unloadGuide();
		return res;
	}

	g_guideText[read] = '\0';
	indexGuideText();
	return RES_OK;
}

static void chooseStartupRom(void)
{
	char base[512];
	if(fsLoadPathFromFile("lastdir.txt", base) != RES_OK)
		strcpy(base, "sdmc:/");

	char selected[512];
	selected[0] = '\0';
	if(browseFiles(base, selected) == RES_OK && selected[0] != '\0')
	{
		fsQuickWrite("autoboot.txt", selected, strlen(selected) + 1);
		saveSelectedFolder(selected);
	}
}

static void chooseStartupFolder(void)
{
	char base[512];
	if(fsLoadPathFromFile("lastdir.txt", base) != RES_OK)
		strcpy(base, "sdmc:/");

	char selected[512];
	selected[0] = '\0';
	if(browseFilesEx(base, selected, true) == RES_OK && selected[0] != '\0')
		saveFolderPath(selected);
}

static void suppressGameplayInput(void)
{
	LGY11_selectInput(0x3FFu);
	LGY11_setInputState(0);
}

static void refreshGameInputSelect(void)
{
	u16 overrides = 0;
	if(g_oafConfig.inputRebinds)
		for(unsigned i = 0; i < 10; i++)
			if(g_oafConfig.buttonMaps[i] != 0) overrides |= 1u<<i;
	if(g_oafConfig.circlePadDpad)
		overrides |= (1u<<4) | (1u<<5) | (1u<<6) | (1u<<7);
	g_gameInputSelect = overrides;
	if(g_menuOpen) suppressGameplayInput();
	else           LGY11_selectInput(g_gameInputSelect);
}

static u8 menuMaxCursor(void)
{
	switch(g_menuPage)
	{
		case MENU_PAGE_MAIN:     return 13;
		case MENU_PAGE_GENERAL:  return 7;
		case MENU_PAGE_OVERLAY:  return 6;
		case MENU_PAGE_VIDEO:    return 4;
		case MENU_PAGE_AUDIO:    return 1;
		case MENU_PAGE_INPUT:    return inputSourceCount() + 2;
		case MENU_PAGE_HOTKEYS:  return OAF_HOTKEY_COUNT - 1;
		case MENU_PAGE_CLOCK:    return 5;
		case MENU_PAGE_GAME:     return 1;
		case MENU_PAGE_STARTUP:  return 2;
		default:                 return 0;
	}
}

static void adjustFloat(float *const val, const float amount, const float min, const float max)
{
	*val += amount;
	if(*val < min) *val = min;
	if(*val > max) *val = max;
}

static void adjustConfigValue(const bool inc)
{
	const s8 dir = inc ? 1 : -1;

	switch(g_menuPage)
	{
		case MENU_PAGE_GENERAL:
			switch(g_menuCursor)
			{
				case 0:
					changeBacklight(dir * g_oafConfig.backlightSteps);
					break;
				case 1:
					if(inc && g_oafConfig.backlightSteps < 20) g_oafConfig.backlightSteps++;
					else if(!inc && g_oafConfig.backlightSteps > 1) g_oafConfig.backlightSteps--;
					break;
				case 2:
					g_oafConfig.directBoot = !g_oafConfig.directBoot;
					break;
				case 3:
					g_oafConfig.useGbaDb = !g_oafConfig.useGbaDb;
					break;
				case 4:
					g_oafConfig.useSavesFolder = !g_oafConfig.useSavesFolder;
					break;
				case 5:
					g_oafConfig.saveOverride = !g_oafConfig.saveOverride;
					break;
				case 6:
					g_oafConfig.colorOverride = !g_oafConfig.colorOverride;
					break;
				case 7:
					g_oafConfig.defaultSave = (g_oafConfig.defaultSave + (inc ? 1 : 15)) % 16;
					break;
			}
			saveGlobalConfig();
			break;

		case MENU_PAGE_OVERLAY:
			switch(g_menuCursor)
			{
				case 0:
					OAF_videoSetBatteryOverlay(!OAF_videoGetBatteryOverlay());
					break;
				case 1:
					g_oafConfig.showBatteryEstimate = !g_oafConfig.showBatteryEstimate;
					break;
				case 2:
					g_oafConfig.overlayOutline = !g_oafConfig.overlayOutline;
					break;
				case 3:
					g_oafConfig.showRomName = !g_oafConfig.showRomName;
					break;
				case 4:
					g_oafConfig.showHotkeyFeedback = !g_oafConfig.showHotkeyFeedback;
					break;
				case 5:
					g_oafConfig.showBrightnessOsd = !g_oafConfig.showBrightnessOsd;
					break;
				case 6:
					g_oafConfig.showChargeWarning = !g_oafConfig.showChargeWarning;
					break;
			}
			saveGlobalConfig();
			break;

		case MENU_PAGE_VIDEO:
			switch(g_menuCursor)
			{
				case 0:
					g_oafConfig.scaler = (g_oafConfig.scaler + (inc ? 1 : 2)) % 3;
					break;
				case 1:
					g_oafConfig.colorProfile = (g_oafConfig.colorProfile + (inc ? 1 : 8)) % 9;
					break;
				case 2:
					adjustFloat(&g_oafConfig.contrast, inc ? 0.1f : -0.1f, 0.f, 2.f);
					break;
				case 3:
					adjustFloat(&g_oafConfig.brightness, inc ? 0.05f : -0.05f, -1.f, 1.f);
					break;
				case 4:
					adjustFloat(&g_oafConfig.saturation, inc ? 0.1f : -0.1f, 0.f, 2.f);
					break;
			}
			saveGlobalConfig();
			break;

		case MENU_PAGE_AUDIO:
			if(g_menuCursor == 0)
			{
				g_oafConfig.audioOut = (g_oafConfig.audioOut + (inc ? 1 : 2)) % 3;
				CODEC_setAudioOutput(g_oafConfig.audioOut);
			}
			else if(g_oafConfig.volume <= 48)
			{
				if(inc)
				{
					if(g_oafConfig.volume == -128) g_oafConfig.volume = -124;
					else if(g_oafConfig.volume < 48) g_oafConfig.volume += 4;
				}
				else
				{
					if(g_oafConfig.volume <= -124) g_oafConfig.volume = -128;
					else g_oafConfig.volume -= 4;
				}
				CODEC_setVolumeOverride(g_oafConfig.volume);
			}
			saveGlobalConfig();
			break;

		case MENU_PAGE_GAME:
			switch(g_menuCursor)
			{
				case 0:
					g_oafConfig.saveSlot = (g_oafConfig.saveSlot + (inc ? 1 : 9)) % 10;
					break;
				case 1:
					if(g_oafConfig.saveType == 255) g_oafConfig.saveType = inc ? 0 : 15;
					else if(inc && g_oafConfig.saveType >= 15) g_oafConfig.saveType = 255;
					else if(!inc && g_oafConfig.saveType == 0) g_oafConfig.saveType = 255;
					else g_oafConfig.saveType += dir;
					break;
			}
			saveGameConfig();
			break;

		case MENU_PAGE_CLOCK:
			switch(g_menuCursor)
			{
				case 0: rtcAdjustField(0, inc ? 1 : -1); break;
				case 1: rtcAdjustField(1, inc ? 1 : -1); break;
				case 2: rtcAdjustField(2, inc ? 1 : -1); break;
				case 3: rtcAdjustField(3, inc ? 1 : -1); break;
				case 4: rtcAdjustField(4, inc ? 1 : -1); break;
				case 5: rtcRestoreRealTime(); break;
			}
			break;
	}
}

static void resetCurrentConfigValue(void)
{
	switch(g_menuPage)
	{
		case MENU_PAGE_GENERAL:
			switch(g_menuCursor)
			{
				case 0:
					g_oafConfig.backlight = 64;
					changeBacklight(0);
					break;
				case 1:
					g_oafConfig.backlightSteps = 5;
					break;
				case 2:
					g_oafConfig.directBoot = false;
					break;
				case 3:
					g_oafConfig.useGbaDb = true;
					break;
				case 4:
					g_oafConfig.useSavesFolder = true;
					break;
				case 5:
					g_oafConfig.saveOverride = false;
					break;
				case 6:
					g_oafConfig.colorOverride = false;
					break;
				case 7:
					g_oafConfig.defaultSave = 14;
					break;
			}
			saveGlobalConfig();
			break;

		case MENU_PAGE_OVERLAY:
			switch(g_menuCursor)
			{
				case 0:
					OAF_videoSetBatteryOverlay(true);
					break;
				case 1:
					g_oafConfig.showBatteryEstimate = true;
					break;
				case 2:
					g_oafConfig.overlayOutline = true;
					break;
				case 3:
					g_oafConfig.showRomName = true;
					break;
				case 4:
					g_oafConfig.showHotkeyFeedback = true;
					break;
				case 5:
					g_oafConfig.showBrightnessOsd = true;
					break;
				case 6:
					g_oafConfig.showChargeWarning = true;
					break;
			}
			saveGlobalConfig();
			break;

		case MENU_PAGE_VIDEO:
			switch(g_menuCursor)
			{
				case 0: g_oafConfig.scaler = 2; break;
				case 1: g_oafConfig.colorProfile = 0; break;
				case 2: g_oafConfig.contrast = 1.f; break;
				case 3: g_oafConfig.brightness = 0.f; break;
				case 4: g_oafConfig.saturation = 1.f; break;
			}
			saveGlobalConfig();
			break;

		case MENU_PAGE_AUDIO:
			if(g_menuCursor == 0)
			{
				g_oafConfig.audioOut = 0;
				CODEC_setAudioOutput(g_oafConfig.audioOut);
			}
			else
			{
				g_oafConfig.volume = 127;
				CODEC_setVolumeOverride(g_oafConfig.volume);
			}
			saveGlobalConfig();
			break;

		case MENU_PAGE_INPUT:
			if(g_menuCursor == 0)      g_oafConfig.inputRebinds = false;
			else if(g_menuCursor == 1) g_oafConfig.circlePadDpad = false;
			else if(g_menuCursor == 2) g_oafConfig.circlePadDeadzone = 220;
			else                       clearInputSourceTarget(g_inputSources[g_menuCursor - 3].key);
			refreshGameInputSelect();
			saveGlobalConfig();
			break;

		case MENU_PAGE_HOTKEYS:
			g_oafConfig.hotkeyMaps[g_menuCursor] = 0;
			saveGlobalConfig();
			break;

		case MENU_PAGE_GAME:
			if(g_menuCursor == 0) g_oafConfig.saveSlot = 0;
			else                  g_oafConfig.saveType = 255;
			saveGameConfig();
			break;

		case MENU_PAGE_CLOCK:
			if(g_menuCursor == 5) rtcRestoreRealTime();
			break;

		default:
			break;
	}
}

static void runHotkeyAction(const OafHotkeyAction action)
{
	switch(action)
	{
		case OAF_HOTKEY_SCREENSHOT:
			OAF_videoRequestScreenshot();
			if(g_oafConfig.showHotkeyFeedback) OAF_videoShowToast("SHOT");
			break;

		case OAF_HOTKEY_BATTERY:
			OAF_videoSetBatteryOverlay(!OAF_videoGetBatteryOverlay());
			if(g_oafConfig.showHotkeyFeedback)
				OAF_videoShowToast(OAF_videoGetBatteryOverlay() ? "BATT ON" : "BATT OFF");
			break;

		case OAF_HOTKEY_BRIGHTNESS_UP:
			changeBacklight(g_oafConfig.backlightSteps);
			break;

		case OAF_HOTKEY_BRIGHTNESS_DOWN:
			changeBacklight(-g_oafConfig.backlightSteps);
			break;

		case OAF_HOTKEY_BACKLIGHT_ON:
			setGameplayBacklight(true);
			if(g_oafConfig.showHotkeyFeedback) OAF_videoShowToast("LIGHT ON");
			break;

		case OAF_HOTKEY_BACKLIGHT_OFF:
			setGameplayBacklight(false);
			if(g_oafConfig.showHotkeyFeedback) OAF_videoShowToast("LIGHT OFF");
			break;

		case OAF_HOTKEY_TIME_PLUS_12H:
			if(rtcApplyDeltaMinutes(12 * 60) && g_oafConfig.showHotkeyFeedback) OAF_videoShowToast("TIME +12H");
			break;

		case OAF_HOTKEY_TIME_MINUS_12H:
			if(rtcApplyDeltaMinutes(-12 * 60) && g_oafConfig.showHotkeyFeedback) OAF_videoShowToast("TIME -12H");
			break;

		case OAF_HOTKEY_HARD_AGB_RESTART:
			if(g_oafConfig.showHotkeyFeedback) OAF_videoShowToast("RESTART");
			break;

		default:
			break;
	}
}

static void updateBacklight(void)
{
}

static OafAction runBoundHotkeys(const u32 kHeld, const u32 kDown)
{
	if(kDown == 0) return OAF_ACTION_NONE;

	for(unsigned i = 0; i < OAF_HOTKEY_COUNT; i++)
	{
		const u32 combo = g_oafConfig.hotkeyMaps[i];
		if(combo != 0 && (kHeld & combo) == combo && (kDown & combo) != 0)
		{
			if(i == OAF_HOTKEY_HARD_AGB_RESTART) return OAF_ACTION_HARD_AGB_RESTART;
			runHotkeyAction((OafHotkeyAction)i);
		}
	}

	return OAF_ACTION_NONE;
}

static Result showFileBrowser(char romAndSavePath[512])
{
	Result res;
	char *lastDir = (char*)calloc(512, 1);
	if(lastDir != NULL)
	{
		do
		{
			// Get last ROM launch path.
			res = fsLoadPathFromFile("lastdir.txt", lastDir);
			if(res != RES_OK)
			{
				if(res == RES_FR_NO_FILE) strcpy(lastDir, "sdmc:/");
				else                      break;
			}

			// Show file browser.
			*romAndSavePath = '\0';
			res = browseFiles(lastDir, romAndSavePath);
			if(res == RES_FR_NO_PATH)
			{
				// Second chance in case the last dir has been deleted.
				strcpy(lastDir, "sdmc:/");
				res = browseFiles(lastDir, romAndSavePath);
				if(res != RES_OK) break;
			}
			else if(res != RES_OK) break;

			size_t cmpLen = strrchr(romAndSavePath, '/') - romAndSavePath;
			if((size_t)(strchr(romAndSavePath, '/') - romAndSavePath) == cmpLen) cmpLen++; // Keep the first '/'.
			if(cmpLen < 512)
			{
				if(cmpLen < strlen(lastDir) || strncmp(lastDir, romAndSavePath, cmpLen) != 0)
				{
					strncpy(lastDir, romAndSavePath, cmpLen);
					lastDir[cmpLen] = '\0';
					res = fsQuickWrite("lastdir.txt", lastDir, cmpLen + 1);
				}
			}
		} while(0);

		free(lastDir);
	}
	else res = RES_OUT_OF_MEM;

	return res;
}

static void rom2GameCfgPath(char romPath[512])
{
	if (g_oafConfig.useSavesFolder)
	{
		// Extract the file name and change the extension.
		// For cfg2SavePath() we need to reserve 2 extra bytes/chars.
		char tmpIniFileName[256];
		safeStrcpy(tmpIniFileName, strrchr(romPath, '/') + 1, 256 - 2);
		strcpy(tmpIniFileName + strlen(tmpIniFileName) - 4, ".ini");

		// Construct the new path.
		strcpy(romPath, OAF_SAVE_DIR "/");
		strcat(romPath, tmpIniFileName);
	}
	else
	{
		// Change the extension to .ini.
		strcpy(romPath + strlen(romPath) - 4, ".ini");
	}
}

static void gameCfg2SavePath(char cfgPath[512], const u8 saveSlot)
{
	if(saveSlot > 9)
	{
		*cfgPath = '\0'; // Prevent using the ROM as save file.
		return;
	}

	static char numberedExt[7] = {'.', 'X', '.', 's', 'a', 'v', '\0'};

	// Change the extension.
	// This relies on rom2GameCfgPath() to reserve 2 extra bytes/chars.
	numberedExt[1] = '0' + saveSlot;
	strcpy(cfgPath + strlen(cfgPath) - 4, (saveSlot == 0 ? ".sav" : numberedExt));
}

Result oafParseConfigEarly(void)
{
	Result res;
	do
	{
		// Create the work dir and switch to it.
		res = fsMakePath(OAF_WORK_DIR);
		if(res != RES_OK && res != RES_FR_EXIST) break;

		res = fChdir(OAF_WORK_DIR);
		if(res != RES_OK) break;

		// Create the saves folder.
		res = fMkdir(OAF_SAVE_DIR);
		if(res != RES_OK && res != RES_FR_EXIST) break;

		// Create screenshots folder.
		res = fMkdir(OAF_SCREENSHOT_DIR);
		if(res != RES_OK && res != RES_FR_EXIST) break;

		// Create guides folder.
		res = fMkdir(OAF_GUIDE_DIR);
		if(res != RES_OK && res != RES_FR_EXIST) break;

		// Parse the config.
		res = parseOafConfig("config.ini", &g_oafConfig, true);
	} while(0);

	return res;
}

Result oafInitAndRun(void)
{
	Result res;
	g_rtcOffsetMinutes = 0;
	char *const filePath = (char*)calloc(512, 1);
	if(filePath != NULL)
	{
		do
		{
			// Try to load the ROM path from autoboot.txt.
			// If this file doesn't exist show the file browser.
			res = fsLoadPathFromFile("autoboot.txt", filePath);
			if(res == RES_FR_NO_FILE)
			{
				res = showFileBrowser(filePath);
				if(res != RES_OK || *filePath == '\0') break;
				ee_puts("Loading...");
			}
			else if(res != RES_OK) break;

			//make copy of rom path
			char *const romFilePath = (char*)calloc(strlen(filePath)+1, 1);
			if(romFilePath == NULL) { res = RES_OUT_OF_MEM; break; }
			strcpy(romFilePath, filePath);
			setPreferredGuideForRom(romFilePath);

			// Load the ROM file.
			u32 romSize;
			res = loadGbaRom(filePath, &romSize);
			if(res != RES_OK) break;

			// Load the per-game config.
			rom2GameCfgPath(filePath);
			safeStrcpy(g_gameConfigPath, filePath, sizeof(g_gameConfigPath));
			res = parseOafConfig(filePath, &g_oafConfig, false);
			if(res != RES_OK && res != RES_FR_NO_FILE) break;

			// Adjust the path for the save file and get save type.
			gameCfg2SavePath(filePath, g_oafConfig.saveSlot);
			u16 saveType;
			if(g_oafConfig.saveType != 0xFF)
				saveType = g_oafConfig.saveType;
			else if(g_oafConfig.useGbaDb || g_oafConfig.saveOverride)
				saveType = getSaveType(&g_oafConfig, romSize, filePath);
			else
				saveType = detectSaveType(romSize, g_oafConfig.defaultSave);

			patchRom(romFilePath, &romSize);
			OAF_videoShowRomName(romFilePath);
			free(romFilePath);

			// Set audio output and volume.
			CODEC_setAudioOutput(g_oafConfig.audioOut);
			CODEC_setVolumeOverride(g_oafConfig.volume);

			// Prepare ARM9 for GBA mode + save loading.
			res = LGY_prepareGbaMode(g_oafConfig.directBoot, saveType, filePath);
			if(res == RES_OK)
			{
				// Initialize video output (frame capture, post processing ect.).
				g_frameReadyEvent = OAF_videoInit();

				// Setup button overrides.
				refreshGameInputSelect();

				// Sync LgyCap start with LCD VBlank.
				GFX_waitForVBlank0();
				LGY11_switchMode();
			}
		} while(0);
	}
	else res = RES_OUT_OF_MEM;

	free(filePath);

	return res;
}

static void closeMenu(void)
{
	g_menuOpen = false;
	consoleClear();
#ifdef NDEBUG
	GFX_setForceBlack(false, true);
	if(MCU_getSystemModel() != SYS_MODEL_2DS)
		GFX_powerOffBacklight(GFX_BL_BOT);
#endif
	LGY11_selectInput(g_gameInputSelect);
	LGY11_setInputState(0);
}

#define UI_W          (52u)
#define UI_BG         "\x1b[40m"
#define UI_PANEL      "\x1b[40m"
#define UI_PANEL_DARK "\x1b[40m"
#define UI_ACCENT     "\x1b[40m"
#define UI_GREEN      "\x1b[47m"
#define UI_YELLOW     "\x1b[40m"
#define UI_FG         "\x1b[37;1m"
#define UI_FG_DIM     "\x1b[36m"
#define UI_FG_DARK    "\x1b[22;30m"
#define UI_RESET      "\x1b[0m"

static void uiMove(const u32 row, const u32 col)
{
	ee_printf("\x1b[%lu;%luH", row, col);
}

static void uiFill(const u32 row, const char *const bg)
{
	uiMove(row, 1);
	ee_printf("%s", bg);
	for(u32 i = 0; i < UI_W; i++) ee_printf(" ");
	ee_printf(UI_RESET);
}

static void uiCenter(const u32 row, const char *const fg, const char *const bg, const char *const text)
{
	u32 len = strlen(text);
	if(len > UI_W) len = UI_W;
	uiMove(row, (UI_W - len) / 2 + 1);
	ee_printf("%s%s%.*s" UI_RESET, bg, fg, (int)len, text);
}

static void uiChip(const u32 row, const u32 col, const char *const bg, const char *const fg,
                   const char *const text)
{
	uiMove(row, col);
	ee_printf("%s%s %s " UI_RESET, bg, fg, text);
}

static void menuHeader(const char *const title)
{
	ee_printf("\x1b[2J");
	g_menuDrawRow = 6;
	for(u32 row = 1; row <= 24; row++) uiFill(row, UI_BG);
	uiFill(1, UI_PANEL_DARK);
	uiFill(2, UI_PANEL_DARK);
	uiFill(3, UI_ACCENT);
	uiFill(4, UI_PANEL);
	uiCenter(1, UI_FG_DIM, UI_PANEL_DARK, "OPEN AGB FIRM");
	uiCenter(2, UI_FG, UI_PANEL_DARK, title);
	uiCenter(3, UI_FG_DIM, UI_ACCENT, "--------------------------------");
	uiChip(4, 3, UI_PANEL_DARK, UI_FG_DIM, "[A] SELECT");
	uiChip(4, 16, UI_PANEL_DARK, UI_FG_DIM, "[B] BACK");
	uiChip(4, 28, UI_PANEL_DARK, UI_FG_DIM, "[SELECT+TOUCH] MENU");
	uiMove(6, 1);
}

static void menuFooter(const char *const hint)
{
	uiFill(22, UI_PANEL_DARK);
	uiFill(23, UI_PANEL_DARK);
	uiCenter(22, UI_FG_DIM, UI_PANEL_DARK, hint);
	uiCenter(23, UI_FG_DIM, UI_PANEL_DARK, "--------------------------------");
}

static const char *guideTitle(void)
{
	if(g_guideFileCount == 0) return "NO GUIDE";
	return g_guideFiles[g_guideFileIndex];
}

static void drawGuide(void)
{
	consoleClear();
	for(u32 row = 1; row <= 24; row++) uiFill(row, UI_BG);
	uiFill(1, UI_PANEL_DARK);
	uiFill(2, UI_PANEL_DARK);
	uiFill(3, UI_ACCENT);
	uiCenter(1, UI_FG_DIM, UI_PANEL_DARK, "GUIDE");
	uiCenter(2, UI_FG, UI_PANEL_DARK, guideTitle());
	uiCenter(3, UI_FG_DIM, UI_ACCENT, "--------------------------------");

	if(g_guideFileCount == 0)
	{
		uiCenter(10, UI_FG, UI_BG, "NO .TXT GUIDES FOUND");
		uiCenter(12, UI_FG_DIM, UI_BG, "/3DS/OPEN_AGB_FIRM/GUIDES");
	}
	else if(loadGuide() != RES_OK || g_guideLineCount == 0)
	{
		uiCenter(10, UI_FG, UI_BG, "GUIDE COULD NOT BE LOADED");
	}
	else
	{
		const u32 maxScroll = (g_guideLineCount > GUIDE_VIEW_ROWS ? g_guideLineCount - GUIDE_VIEW_ROWS : 0);
		if(g_guideScroll > maxScroll) g_guideScroll = maxScroll;

		for(u32 i = 0; i < GUIDE_VIEW_ROWS; i++)
		{
			const u32 lineIdx = g_guideScroll + i;
			if(lineIdx >= g_guideLineCount) break;

			uiFill(5 + i, UI_BG);
			uiMove(5 + i, 3);
			ee_printf(UI_BG UI_FG "%.*s" UI_RESET, g_guideLines[lineIdx].len, g_guideLines[lineIdx].ptr);
		}

		char pos[32];
		ee_snprintf(pos, sizeof(pos), "%lu/%lu", (unsigned long)(g_guideScroll + 1),
		            (unsigned long)g_guideLineCount);
		uiCenter(20, UI_FG_DIM, UI_BG, pos);
	}

	uiFill(22, UI_PANEL_DARK);
	uiFill(23, UI_PANEL_DARK);
	uiChip(22, 3, UI_PANEL_DARK, UI_FG_DIM, "< GUIDE");
	uiChip(22, 21, UI_PANEL_DARK, UI_FG_DIM, "CLOSE");
	uiChip(22, 39, UI_PANEL_DARK, UI_FG_DIM, "GUIDE >");
	uiCenter(23, UI_FG_DIM, UI_PANEL_DARK, "TOUCH LEFT/RIGHT TEXT TO SCROLL");
	GFX_flushBuffers();
}

static void closeGuide(void)
{
	g_guideOpen = false;
	g_guideTouchLock = true;
	consoleClear();
#ifdef NDEBUG
	GFX_setForceBlack(false, true);
	if(MCU_getSystemModel() != SYS_MODEL_2DS)
		GFX_powerOffBacklight(GFX_BL_BOT);
#endif
}

static void openGuide(void)
{
	scanGuides();
	g_guideOpen = true;
	g_guideScroll = 0;
	GFX_setForceBlack(false, false);
	GFX_powerOnBacklight(GFX_BL_BOT);
	drawGuide();
}

static void switchGuide(const bool next)
{
	if(g_guideFileCount <= 1) return;
	if(next) g_guideFileIndex = (g_guideFileIndex + 1) % g_guideFileCount;
	else     g_guideFileIndex = (g_guideFileIndex == 0 ? g_guideFileCount - 1 : g_guideFileIndex - 1);
	updateGuidePathFromIndex();
	drawGuide();
}

static void scrollGuide(const bool down)
{
	const u32 maxScroll = (g_guideLineCount > GUIDE_VIEW_ROWS ? g_guideLineCount - GUIDE_VIEW_ROWS : 0);
	if(down)
	{
		g_guideScroll += GUIDE_VIEW_ROWS;
		if(g_guideScroll > maxScroll) g_guideScroll = maxScroll;
	}
	else
	{
		if(g_guideScroll > GUIDE_VIEW_ROWS) g_guideScroll -= GUIDE_VIEW_ROWS;
		else                               g_guideScroll = 0;
	}
	drawGuide();
}

static void updateGuide(const u32 kDown)
{
	if((kDown & KEY_TOUCH) == 0) return;

	const TouchPos *const touch = hidGetTouchPosPtr();
	if(touch->y >= 200)
	{
		if(touch->x < 110)      switchGuide(false);
		else if(touch->x > 210) switchGuide(true);
		else                    closeGuide();
	}
	else
	{
		scrollGuide(touch->x >= 160);
	}
}

static void menuRowAt(const u32 row, const bool selected, const char *const label, const char *const value)
{
	const char *const bg = selected ? UI_GREEN : UI_BG;
	const char *const fg = selected ? UI_FG_DARK : UI_FG;
	char buf[54];
	if(value != NULL) ee_snprintf(buf, sizeof(buf), "%s  %s", label, value);
	else              safeStrcpy(buf, label, sizeof(buf));

	uiFill(row, bg);
	uiMove(row, 3);
	ee_printf("%s%s%c %-47.47s" UI_RESET, bg, fg, selected ? '>' : ' ', buf);
}

static void menuRow(const bool selected, const char *const label, const char *const value)
{
	menuRowAt(g_menuDrawRow++, selected, label, value);
	if(g_menuDrawRow > 21) g_menuDrawRow = 6;
}

static void menuRowNum(const bool selected, const char *const label, const int value)
{
	char buf[16];
	ee_snprintf(buf, sizeof(buf), "%d", value);
	menuRow(selected, label, buf);
}

static void menuRowNumAt(const u32 row, const bool selected, const char *const label, const int value)
{
	char buf[16];
	ee_snprintf(buf, sizeof(buf), "%d", value);
	menuRowAt(row, selected, label, buf);
}

static void menuComboRowAt(const u32 row, const bool selected, const char *const label, const u32 combo)
{
	const char *const bg = selected ? UI_GREEN : UI_BG;
	const char *const fg = selected ? UI_FG_DARK : UI_FG;
	uiFill(row, bg);
	uiMove(row, 3);
	ee_printf("%s%s%c %-13.13s " UI_RESET "%s%s", bg, fg, selected ? '>' : ' ', label, bg, fg);
	printCombo(combo);
	for(u32 i = 0; i < 18; i++) ee_printf(" ");
	ee_printf(UI_RESET);
}

static void menuComboRow(const bool selected, const char *const label, const u32 combo)
{
	menuComboRowAt(g_menuDrawRow++, selected, label, combo);
	if(g_menuDrawRow > 21) g_menuDrawRow = 6;
}

static void menuRedirectRowAt(const u32 row, const bool selected, const char *const source, const char *const target)
{
	const char *const bg = selected ? UI_GREEN : UI_BG;
	const char *const fg = selected ? UI_FG_DARK : UI_FG;
	uiFill(row, bg);
	uiMove(row, 3);
	ee_printf("%s%s%c %-12.12s -> %-10.10s" UI_RESET, bg, fg, selected ? '>' : ' ', source, target);
}

static void menuRedirectRow(const bool selected, const char *const source, const char *const target)
{
	menuRedirectRowAt(g_menuDrawRow++, selected, source, target);
	if(g_menuDrawRow > 21) g_menuDrawRow = 6;
}

static void drawMenuCursorRow(const u8 cursor, const bool selected)
{
	const u32 row = 6 + cursor;
	if(cursor > menuMaxCursor() || row > 21) return;

	switch(g_menuPage)
	{
		case MENU_PAGE_MAIN:
		{
			static const char *const labels[] =
			{
				"Resume", "Screenshot", "Guide", "System", "Overlay", "Picture",
				"Sound", "Controls", "Hotkeys", "Clock", "Cartridge", "Boot", "Reboot 3DS", "Power off"
			};
			menuRowAt(row, selected, labels[cursor], NULL);
			break;
		}

		case MENU_PAGE_GENERAL:
			switch(cursor)
			{
				case 0: menuRowNumAt(row, selected, "Backlight", g_oafConfig.backlight); break;
				case 1: menuRowNumAt(row, selected, "Step", g_oafConfig.backlightSteps); break;
				case 2: menuRowAt(row, selected, "Direct boot", boolString(g_oafConfig.directBoot)); break;
				case 3: menuRowAt(row, selected, "GBA DB", boolString(g_oafConfig.useGbaDb)); break;
				case 4: menuRowAt(row, selected, "Saves folder", boolString(g_oafConfig.useSavesFolder)); break;
				case 5: menuRowAt(row, selected, "Save override", boolString(g_oafConfig.saveOverride)); break;
				case 6: menuRowAt(row, selected, "Color override", boolString(g_oafConfig.colorOverride)); break;
				case 7: menuRowAt(row, selected, "Default save", saveTypeString(g_oafConfig.defaultSave)); break;
			}
			break;

		case MENU_PAGE_OVERLAY:
			switch(cursor)
			{
				case 0: menuRowAt(row, selected, "Battery/time", OAF_videoGetBatteryOverlay() ? "ON" : "OFF"); break;
				case 1: menuRowAt(row, selected, "Battery ETA", boolString(g_oafConfig.showBatteryEstimate)); break;
				case 2: menuRowAt(row, selected, "Text outline", boolString(g_oafConfig.overlayOutline)); break;
				case 3: menuRowAt(row, selected, "ROM name", boolString(g_oafConfig.showRomName)); break;
				case 4: menuRowAt(row, selected, "Hotkey hints", boolString(g_oafConfig.showHotkeyFeedback)); break;
				case 5: menuRowAt(row, selected, "Brightness OSD", boolString(g_oafConfig.showBrightnessOsd)); break;
				case 6: menuRowAt(row, selected, "Charge warn", boolString(g_oafConfig.showChargeWarning)); break;
			}
			break;

		case MENU_PAGE_VIDEO:
		{
			char contrast[16], brightness[16], saturation[16];
			formatFixed(contrast, sizeof(contrast), g_oafConfig.contrast, 2);
			formatFixed(brightness, sizeof(brightness), g_oafConfig.brightness, 2);
			formatFixed(saturation, sizeof(saturation), g_oafConfig.saturation, 2);
			switch(cursor)
			{
				case 0: menuRowAt(row, selected, "Scaler", scalerString(g_oafConfig.scaler)); break;
				case 1: menuRowAt(row, selected, "Color", colorProfileString(g_oafConfig.colorProfile)); break;
				case 2: menuRowAt(row, selected, "Contrast", contrast); break;
				case 3: menuRowAt(row, selected, "Brightness", brightness); break;
				case 4: menuRowAt(row, selected, "Saturation", saturation); break;
			}
			break;
		}

		case MENU_PAGE_AUDIO:
		{
			char volumeBuf[16];
			const char *const volume =
				(g_oafConfig.volume > 48 ? "slider" : (g_oafConfig.volume == -128 ? "mute" : NULL));
			if(volume != NULL) safeStrcpy(volumeBuf, volume, sizeof(volumeBuf));
			else               ee_snprintf(volumeBuf, sizeof(volumeBuf), "%d", g_oafConfig.volume);
			if(cursor == 0) menuRowAt(row, selected, "Output", audioOutString(g_oafConfig.audioOut));
			else            menuRowAt(row, selected, "Volume", volumeBuf);
			break;
		}

		case MENU_PAGE_INPUT:
			if(cursor == 0)      menuRowAt(row, selected, "Enabled", boolString(g_oafConfig.inputRebinds));
			else if(cursor == 1) menuRowAt(row, selected, "Circle Pad", boolString(g_oafConfig.circlePadDpad));
			else if(cursor == 2) menuRowNumAt(row, selected, "CP deadzone", g_oafConfig.circlePadDeadzone);
			else
			{
				const InputSource *const source = &g_inputSources[cursor - 3];
				menuRedirectRowAt(row, selected, source->name, inputSourceTargetName(source->key));
			}
			break;

		case MENU_PAGE_HOTKEYS:
			menuComboRowAt(row, selected, hotkeyName((OafHotkeyAction)cursor), g_oafConfig.hotkeyMaps[cursor]);
			break;

		case MENU_PAGE_CLOCK:
		{
			RtcTimeDate td;
			char buf[16] = "??";
			if(MCU_getRtcTimeDate(&td))
			{
				switch(cursor)
				{
					case 0: ee_snprintf(buf, sizeof(buf), "20%02u", bcdToInt(td.year)); break;
					case 1: ee_snprintf(buf, sizeof(buf), "%02u", bcdToInt(td.mon)); break;
					case 2: ee_snprintf(buf, sizeof(buf), "%02u", bcdToInt(td.day)); break;
					case 3: ee_snprintf(buf, sizeof(buf), "%02u", bcdToInt(td.hour)); break;
					case 4: ee_snprintf(buf, sizeof(buf), "%02u", bcdToInt(td.min)); break;
					default: break;
				}
			}
			if(cursor == 0) menuRowAt(row, selected, "Year", buf);
			else if(cursor == 1) menuRowAt(row, selected, "Month", buf);
			else if(cursor == 2) menuRowAt(row, selected, "Day", buf);
			else if(cursor == 3) menuRowAt(row, selected, "Hour", buf);
			else if(cursor == 4) menuRowAt(row, selected, "Minute", buf);
			else                 menuRowAt(row, selected, "Reset temp shift", "APPLY");
			break;
		}

		case MENU_PAGE_GAME:
			if(cursor == 0) menuRowNumAt(row, selected, "Save slot", g_oafConfig.saveSlot);
			else            menuRowAt(row, selected, "Save type", saveTypeString(g_oafConfig.saveType));
			break;

		case MENU_PAGE_STARTUP:
			if(cursor == 0)      menuRowAt(row, selected, "Default folder", "SET");
			else if(cursor == 1) menuRowAt(row, selected, "Startup ROM", "SET");
			else                 menuRowAt(row, selected, "Startup ROM", "CLEAR");
			break;

		default:
			break;
	}
}

static void drawMenu(void)
{
	consoleClear();

	const char *const volume =
		(g_oafConfig.volume > 48 ? "slider" : (g_oafConfig.volume == -128 ? "mute" : NULL));

	if(g_bindingInput != 0xFF)
	{
		menuHeader("LINK PORT");
		uiCenter(8, UI_FG, UI_BG, inputName(g_bindingInput));
		uiCenter(11, UI_FG_DIM, UI_BG, "HOLD COMBO FOR 3 SECONDS");
		uiCenter(12, UI_FG_DIM, UI_BG, "A/B/X ARE IGNORED");
		menuFooter("[HOLD] SET   [X] CLEAR   [B] CANCEL");
		GFX_flushBuffers();
		return;
	}

	if(g_bindingHotkey != 0xFF)
	{
		menuHeader("SHORTCUT");
		uiCenter(8, UI_FG, UI_BG, hotkeyName((OafHotkeyAction)g_bindingHotkey));
		uiCenter(11, UI_FG_DIM, UI_BG, "HOLD COMBO FOR 3 SECONDS");
		uiCenter(12, UI_FG_DIM, UI_BG, "A/B/X ARE IGNORED");
		menuFooter("[HOLD] SET   [X] CLEAR   [B] CANCEL");
		GFX_flushBuffers();
		return;
	}

	if(g_confirmAction != 0)
	{
		if(g_confirmAction == CONFIRM_INPUT_BIND)
		{
			menuHeader("CAUTION");
			uiCenter(10, UI_FG, UI_BG, "REBINDING GBA INPUT CAN");
			uiCenter(11, UI_FG, UI_BG, "MAKE A GAME HARD TO CONTROL");
			menuFooter("[A] CONTINUE   [B] CANCEL");
		}
		else
		{
			menuHeader("CONFIRM");
			uiCenter(10, UI_FG, UI_BG,
			         g_confirmAction == CONFIRM_REBOOT ? "REBOOT 3DS?" : "POWER OFF?");
			menuFooter("[A] CONFIRM   [B] CANCEL");
		}
	}
	else if(g_menuPage == MENU_PAGE_GENERAL)
	{
		menuHeader("SYSTEM");
		menuRowNum(g_menuCursor == 0, "Backlight", g_oafConfig.backlight);
		menuRowNum(g_menuCursor == 1, "Step", g_oafConfig.backlightSteps);
		menuRow(g_menuCursor == 2, "Direct boot", boolString(g_oafConfig.directBoot));
		menuRow(g_menuCursor == 3, "GBA DB", boolString(g_oafConfig.useGbaDb));
		menuRow(g_menuCursor == 4, "Saves folder", boolString(g_oafConfig.useSavesFolder));
		menuRow(g_menuCursor == 5, "Save override", boolString(g_oafConfig.saveOverride));
		menuRow(g_menuCursor == 6, "Color override", boolString(g_oafConfig.colorOverride));
		menuRow(g_menuCursor == 7, "Default save", saveTypeString(g_oafConfig.defaultSave));
		menuFooter("[A]/[L/R] CHANGE   [Y] DEFAULT   [B] BACK");
	}
	else if(g_menuPage == MENU_PAGE_OVERLAY)
	{
		menuHeader("OVERLAY");
		menuRow(g_menuCursor == 0, "Battery/time", OAF_videoGetBatteryOverlay() ? "ON" : "OFF");
		menuRow(g_menuCursor == 1, "Battery ETA", boolString(g_oafConfig.showBatteryEstimate));
		menuRow(g_menuCursor == 2, "Text outline", boolString(g_oafConfig.overlayOutline));
		menuRow(g_menuCursor == 3, "ROM name", boolString(g_oafConfig.showRomName));
		menuRow(g_menuCursor == 4, "Hotkey hints", boolString(g_oafConfig.showHotkeyFeedback));
		menuRow(g_menuCursor == 5, "Brightness OSD", boolString(g_oafConfig.showBrightnessOsd));
		menuRow(g_menuCursor == 6, "Charge warn", boolString(g_oafConfig.showChargeWarning));
		menuFooter("[A]/[L/R] CHANGE   [Y] DEFAULT   [B] BACK");
	}
	else if(g_menuPage == MENU_PAGE_VIDEO)
	{
		char contrast[16], brightness[16], saturation[16];
		formatFixed(contrast, sizeof(contrast), g_oafConfig.contrast, 2);
		formatFixed(brightness, sizeof(brightness), g_oafConfig.brightness, 2);
		formatFixed(saturation, sizeof(saturation), g_oafConfig.saturation, 2);

		menuHeader("PICTURE");
		menuRow(g_menuCursor == 0, "Scaler", scalerString(g_oafConfig.scaler));
		menuRow(g_menuCursor == 1, "Color", colorProfileString(g_oafConfig.colorProfile));
		menuRow(g_menuCursor == 2, "Contrast", contrast);
		menuRow(g_menuCursor == 3, "Brightness", brightness);
		menuRow(g_menuCursor == 4, "Saturation", saturation);
		menuFooter("[LEFT/RIGHT] CHANGE   [Y] DEFAULT   [B] BACK");
	}
	else if(g_menuPage == MENU_PAGE_AUDIO)
	{
		char volumeBuf[16];
		if(volume != NULL) safeStrcpy(volumeBuf, volume, sizeof(volumeBuf));
		else               ee_snprintf(volumeBuf, sizeof(volumeBuf), "%d", g_oafConfig.volume);

		menuHeader("SOUND");
		menuRow(g_menuCursor == 0, "Output", audioOutString(g_oafConfig.audioOut));
		menuRow(g_menuCursor == 1, "Volume", volumeBuf);
		menuFooter("[A] MODE  [L/R] LEVEL  [Y] DEFAULT  [B] BACK");
	}
	else if(g_menuPage == MENU_PAGE_INPUT)
	{
		menuHeader("CONTROLS");
		menuRow(g_menuCursor == 0, "Enabled", boolString(g_oafConfig.inputRebinds));
		menuRow(g_menuCursor == 1, "Circle Pad", boolString(g_oafConfig.circlePadDpad));
		menuRowNum(g_menuCursor == 2, "CP deadzone", g_oafConfig.circlePadDeadzone);
		for(unsigned i = 0; i < inputSourceCount(); i++)
			menuRedirectRow(g_menuCursor == i + 3, g_inputSources[i].name,
			                inputSourceTargetName(g_inputSources[i].key));
		menuFooter("[A]/[L/R] TARGET  [X]/[Y] OFF  CPAD MAY LAG");
	}
	else if(g_menuPage == MENU_PAGE_HOTKEYS)
	{
		menuHeader("HOTKEYS");
		for(unsigned i = 0; i < OAF_HOTKEY_COUNT; i++)
			menuComboRow(g_menuCursor == i, hotkeyName((OafHotkeyAction)i), g_oafConfig.hotkeyMaps[i]);
		menuFooter("[A] BIND   [X]/[Y] CLEAR   [B] BACK");
	}
	else if(g_menuPage == MENU_PAGE_CLOCK)
	{
		RtcTimeDate td;
		char year[16] = "??", mon[16] = "??", day[16] = "??", hour[16] = "??", min[16] = "??";
		if(MCU_getRtcTimeDate(&td))
		{
			ee_snprintf(year, sizeof(year), "20%02u", bcdToInt(td.year));
			ee_snprintf(mon, sizeof(mon), "%02u", bcdToInt(td.mon));
			ee_snprintf(day, sizeof(day), "%02u", bcdToInt(td.day));
			ee_snprintf(hour, sizeof(hour), "%02u", bcdToInt(td.hour));
			ee_snprintf(min, sizeof(min), "%02u", bcdToInt(td.min));
		}

		menuHeader("CLOCK");
		menuRow(g_menuCursor == 0, "Year", year);
		menuRow(g_menuCursor == 1, "Month", mon);
		menuRow(g_menuCursor == 2, "Day", day);
		menuRow(g_menuCursor == 3, "Hour", hour);
		menuRow(g_menuCursor == 4, "Minute", min);
		menuRow(g_menuCursor == 5, "Reset temp shift", "APPLY");
		menuFooter("[A]/[L/R] CHANGE   [B] BACK");
	}
	else if(g_menuPage == MENU_PAGE_GAME)
	{
		menuHeader("CARTRIDGE");
		menuRowNum(g_menuCursor == 0, "Save slot", g_oafConfig.saveSlot);
		menuRow(g_menuCursor == 1, "Save type", saveTypeString(g_oafConfig.saveType));
		menuFooter("[L/R] CHANGE   [Y] DEFAULT   [B] BACK   REBOOT");
	}
	else if(g_menuPage == MENU_PAGE_STARTUP)
	{
		menuHeader("BOOT");
		menuRow(g_menuCursor == 0, "Default folder", "SET");
		menuRow(g_menuCursor == 1, "Startup ROM", "SET");
		menuRow(g_menuCursor == 2, "Startup ROM", "CLEAR");
		menuFooter("[A] SELECT   [B] BACK");
	}
	else
	{
		menuHeader("MAIN MENU");
		menuRow(g_menuCursor == 0, "Resume", NULL);
		menuRow(g_menuCursor == 1, "Screenshot", NULL);
		menuRow(g_menuCursor == 2, "Guide", NULL);
		menuRow(g_menuCursor == 3, "System", NULL);
		menuRow(g_menuCursor == 4, "Overlay", NULL);
		menuRow(g_menuCursor == 5, "Picture", NULL);
		menuRow(g_menuCursor == 6, "Sound", NULL);
		menuRow(g_menuCursor == 7, "Controls", NULL);
		menuRow(g_menuCursor == 8, "Hotkeys", NULL);
		menuRow(g_menuCursor == 9, "Clock", NULL);
		menuRow(g_menuCursor == 10, "Cartridge", NULL);
		menuRow(g_menuCursor == 11, "Boot", NULL);
		menuRow(g_menuCursor == 12, "Reboot 3DS", NULL);
		menuRow(g_menuCursor == 13, "Power off", NULL);
		menuFooter("[A] SELECT   [B] CLOSE");
	}
	GFX_flushBuffers();
}

static void redrawCurrentMenuRow(void)
{
	drawMenuCursorRow(g_menuCursor, true);
	GFX_flushBuffers();
}

static void redrawMenuCursorMove(const u8 oldCursor)
{
	drawMenuCursorRow(oldCursor, false);
	drawMenuCursorRow(g_menuCursor, true);
	GFX_flushBuffers();
}

static void openMenu(void)
{
	g_menuOpen = true;
	g_menuCursor = 0;
	g_confirmAction = 0;
	g_menuPage = MENU_PAGE_MAIN;
	g_bindingHotkey = 0xFF;
	g_bindingInput = 0xFF;
	g_bindHoldCombo = 0;
	g_bindHoldFrames = 0;
	GFX_setForceBlack(false, false);
	GFX_powerOnBacklight(GFX_BL_BOT);
	suppressGameplayInput();
	drawMenu();
}

static OafAction updateMenu(const u32 kDown)
{
	if(g_bindingInput != 0xFF)
	{
		if(kDown & KEY_B)
		{
			g_bindingInput = 0xFF;
			g_bindHoldCombo = 0;
			g_bindHoldFrames = 0;
			drawMenu();
		}
		else if(kDown & KEY_X)
		{
			g_oafConfig.buttonMaps[g_bindingInput] = 0;
			refreshGameInputSelect();
			saveGlobalConfig();
			g_bindingInput = 0xFF;
			g_bindHoldCombo = 0;
			g_bindHoldFrames = 0;
			drawMenu();
		}
		else
		{
			const u32 combo = getExtendedKeysHeld() & ~(KEY_A | KEY_B | KEY_X);
			if(combo != 0)
			{
				if(combo == g_bindHoldCombo) g_bindHoldFrames++;
				else
				{
					g_bindHoldCombo = combo;
					g_bindHoldFrames = 1;
				}

				if(g_bindHoldFrames >= BIND_HOLD_FRAMES)
				{
					g_oafConfig.buttonMaps[g_bindingInput] = combo;
					refreshGameInputSelect();
					saveGlobalConfig();
					g_bindingInput = 0xFF;
					g_bindHoldCombo = 0;
					g_bindHoldFrames = 0;
					drawMenu();
				}
			}
			else
			{
				g_bindHoldCombo = 0;
				g_bindHoldFrames = 0;
			}
		}

		return OAF_ACTION_NONE;
	}

	if(g_bindingHotkey != 0xFF)
	{
		if(kDown & KEY_B)
		{
			g_bindingHotkey = 0xFF;
			g_bindHoldCombo = 0;
			g_bindHoldFrames = 0;
			drawMenu();
		}
		else if(kDown & KEY_X)
		{
			g_oafConfig.hotkeyMaps[g_bindingHotkey] = 0;
			saveGlobalConfig();
			g_bindingHotkey = 0xFF;
			g_bindHoldCombo = 0;
			g_bindHoldFrames = 0;
			drawMenu();
		}
		else
		{
			const u32 combo = getExtendedKeysHeld() & ~(KEY_A | KEY_B | KEY_X);
			if(combo != 0)
			{
				if(combo == g_bindHoldCombo) g_bindHoldFrames++;
				else
				{
					g_bindHoldCombo = combo;
					g_bindHoldFrames = 1;
				}

				if(g_bindHoldFrames >= BIND_HOLD_FRAMES)
				{
					g_oafConfig.hotkeyMaps[g_bindingHotkey] = combo;
					saveGlobalConfig();
					g_bindingHotkey = 0xFF;
					g_bindHoldCombo = 0;
					g_bindHoldFrames = 0;
					drawMenu();
				}
			}
			else
			{
				g_bindHoldCombo = 0;
				g_bindHoldFrames = 0;
			}
		}

		return OAF_ACTION_NONE;
	}

	if(g_confirmAction != 0)
	{
		if(kDown & KEY_B)
		{
			g_confirmAction = 0;
			drawMenu();
		}
		else if(kDown & KEY_A)
		{
			if(g_confirmAction == CONFIRM_INPUT_BIND)
			{
				g_confirmAction = 0;
				g_bindingInput = g_menuCursor - 3;
				g_bindHoldCombo = 0;
				g_bindHoldFrames = 0;
				drawMenu();
				return OAF_ACTION_NONE;
			}

			const OafAction action = (g_confirmAction == CONFIRM_REBOOT ? OAF_ACTION_REBOOT : OAF_ACTION_POWER_OFF);
			g_confirmAction = 0;
			closeMenu();
			return action;
		}

		return OAF_ACTION_NONE;
	}

	if(kDown & KEY_B)
	{
		if(g_menuPage != MENU_PAGE_MAIN)
		{
			g_menuPage = MENU_PAGE_MAIN;
			g_menuCursor = 0;
			drawMenu();
		}
		else closeMenu();
		return OAF_ACTION_NONE;
	}

	if((kDown & KEY_Y) && g_menuPage != MENU_PAGE_MAIN && g_menuPage != MENU_PAGE_STARTUP)
	{
		resetCurrentConfigValue();
		redrawCurrentMenuRow();
		return OAF_ACTION_NONE;
	}

	if(kDown & KEY_DUP)
	{
		const u8 oldCursor = g_menuCursor;
		const u8 maxCursor = menuMaxCursor();
		g_menuCursor = (g_menuCursor == 0 ? maxCursor : g_menuCursor - 1);
		redrawMenuCursorMove(oldCursor);
	}
	else if(kDown & KEY_DDOWN)
	{
		const u8 oldCursor = g_menuCursor;
		const u8 maxCursor = menuMaxCursor();
		g_menuCursor = (g_menuCursor == maxCursor ? 0 : g_menuCursor + 1);
		redrawMenuCursorMove(oldCursor);
	}

	const bool adjustablePage = (g_menuPage == MENU_PAGE_GENERAL || g_menuPage == MENU_PAGE_OVERLAY ||
	                             g_menuPage == MENU_PAGE_VIDEO || g_menuPage == MENU_PAGE_AUDIO ||
	                             g_menuPage == MENU_PAGE_CLOCK || g_menuPage == MENU_PAGE_GAME);
	if((kDown & KEY_DLEFT) && adjustablePage)
	{
		adjustConfigValue(false);
		redrawCurrentMenuRow();
	}
	else if((kDown & KEY_DRIGHT) && adjustablePage)
	{
		adjustConfigValue(true);
		redrawCurrentMenuRow();
	}

	if(g_menuPage == MENU_PAGE_INPUT)
	{
		if(g_menuCursor == 0)
		{
			if(kDown & (KEY_A | KEY_DLEFT | KEY_DRIGHT))
			{
				g_oafConfig.inputRebinds = !g_oafConfig.inputRebinds;
				refreshGameInputSelect();
				saveGlobalConfig();
				redrawCurrentMenuRow();
			}

			return OAF_ACTION_NONE;
		}

		if(g_menuCursor == 1)
		{
			if(kDown & (KEY_A | KEY_DLEFT | KEY_DRIGHT))
			{
				g_oafConfig.circlePadDpad = !g_oafConfig.circlePadDpad;
				refreshGameInputSelect();
				saveGlobalConfig();
				redrawCurrentMenuRow();
			}

			return OAF_ACTION_NONE;
		}

		if(g_menuCursor == 2)
		{
			if(kDown & KEY_DLEFT)
			{
				if(g_oafConfig.circlePadDeadzone > 32) g_oafConfig.circlePadDeadzone -= 8;
				saveGlobalConfig();
				redrawCurrentMenuRow();
			}
			else if(kDown & KEY_DRIGHT)
			{
				if(g_oafConfig.circlePadDeadzone < 1024) g_oafConfig.circlePadDeadzone += 8;
				saveGlobalConfig();
				redrawCurrentMenuRow();
			}

			return OAF_ACTION_NONE;
		}

		const u32 source = g_inputSources[g_menuCursor - 3].key;
		if(kDown & KEY_X)
		{
			clearInputSourceTarget(source);
			refreshGameInputSelect();
			saveGlobalConfig();
			redrawCurrentMenuRow();
		}
		else if(kDown & KEY_DLEFT)
		{
			cycleInputSourceTarget(source, false);
			refreshGameInputSelect();
			saveGlobalConfig();
			redrawCurrentMenuRow();
		}
		else if(kDown & (KEY_A | KEY_DRIGHT))
		{
			cycleInputSourceTarget(source, true);
			refreshGameInputSelect();
			saveGlobalConfig();
			redrawCurrentMenuRow();
		}

		return OAF_ACTION_NONE;
	}

	if(g_menuPage == MENU_PAGE_HOTKEYS)
	{
		if(kDown & KEY_X)
		{
			g_oafConfig.hotkeyMaps[g_menuCursor] = 0;
			saveGlobalConfig();
			redrawCurrentMenuRow();
		}
		else if(kDown & KEY_A)
		{
			g_bindingHotkey = g_menuCursor;
			g_bindHoldCombo = 0;
			g_bindHoldFrames = 0;
			drawMenu();
		}

		return OAF_ACTION_NONE;
	}

	if(!(kDown & KEY_A)) return OAF_ACTION_NONE;

	if(g_menuPage != MENU_PAGE_MAIN)
	{
		if(g_menuPage == MENU_PAGE_STARTUP)
		{
			if(g_menuCursor == 0)
			{
				chooseStartupFolder();
				drawMenu();
			}
			else if(g_menuCursor == 1)
			{
				chooseStartupRom();
				drawMenu();
			}
			else
			{
				fUnlink("autoboot.txt");
				drawMenu();
			}
		}
		else if(g_menuPage == MENU_PAGE_AUDIO && g_menuCursor == 1)
		{
			if(g_oafConfig.volume > 48) g_oafConfig.volume = -20;
			else                        g_oafConfig.volume = 127;
			CODEC_setVolumeOverride(g_oafConfig.volume);
			OAF_videoShowToast(g_oafConfig.volume > 48 ? "VOL SLIDER" : (g_oafConfig.volume == -128 ? "MUTE" : "VOL MANUAL"));
			saveGlobalConfig();
			redrawCurrentMenuRow();
		}
		else
		{
			adjustConfigValue(true);
			redrawCurrentMenuRow();
		}

		return OAF_ACTION_NONE;
	}

	switch(g_menuCursor)
	{
		case 0:
			closeMenu();
			break;

		case 1:
			OAF_videoRequestScreenshot();
			OAF_videoShowToast("SHOT");
			closeMenu();
			break;

		case 2:
			closeMenu();
			openGuide();
			break;

		case 3:
			g_menuPage = MENU_PAGE_GENERAL;
			g_menuCursor = 0;
			drawMenu();
			break;

		case 4:
			g_menuPage = MENU_PAGE_OVERLAY;
			g_menuCursor = 0;
			drawMenu();
			break;

		case 5:
			g_menuPage = MENU_PAGE_VIDEO;
			g_menuCursor = 0;
			drawMenu();
			break;

		case 6:
			g_menuPage = MENU_PAGE_AUDIO;
			g_menuCursor = 0;
			drawMenu();
			break;

		case 7:
			g_menuPage = MENU_PAGE_INPUT;
			g_menuCursor = 0;
			drawMenu();
			break;

		case 8:
			g_menuPage = MENU_PAGE_HOTKEYS;
			g_menuCursor = 0;
			drawMenu();
			break;

		case 9:
			g_menuPage = MENU_PAGE_CLOCK;
			g_menuCursor = 0;
			drawMenu();
			break;

		case 10:
			g_menuPage = MENU_PAGE_GAME;
			g_menuCursor = 0;
			drawMenu();
			break;

		case 11:
			g_menuPage = MENU_PAGE_STARTUP;
			g_menuCursor = 0;
			drawMenu();
			break;

		case 12:
			g_confirmAction = CONFIRM_REBOOT;
			drawMenu();
			break;

		case 13:
			g_confirmAction = CONFIRM_POWER_OFF;
			drawMenu();
			break;
	}

	return OAF_ACTION_NONE;
}

OafAction oafUpdate(void)
{
	const u32 *const maps = g_oafConfig.buttonMaps;
	const u32 rawKHeld = getExtendedKeysHeld();
	const u32 rawKDown = hidKeysDown() | (rawKHeld & ~g_prevExtendedKeys);
	g_prevExtendedKeys = rawKHeld;

	const bool guideWasOpen = g_guideOpen;
	if(guideWasOpen) updateGuide(rawKDown);
	if(g_guideTouchLock && (rawKHeld & KEY_TOUCH) == 0) g_guideTouchLock = false;

	const bool consumeTouch = guideWasOpen || g_guideTouchLock;
	const u32 kHeld = (consumeTouch ? rawKHeld & ~KEY_TOUCH : rawKHeld);
	const u32 kDown = (consumeTouch ? rawKDown & ~KEY_TOUCH : rawKDown);

	if(!guideWasOpen && (kHeld & (KEY_SELECT | KEY_TOUCH)) == (KEY_SELECT | KEY_TOUCH) &&
	   (kDown & (KEY_SELECT | KEY_TOUCH)) != 0)
	{
		if(g_menuOpen) closeMenu();
		else           openMenu();
	}

	if(g_menuOpen)
	{
		suppressGameplayInput();
		const OafAction action = updateMenu(kDown);
		if(g_menuOpen) suppressGameplayInput();
		CODEC_runHeadphoneDetection();
		waitForEvent(g_frameReadyEvent);
		clearEvent(g_frameReadyEvent);
		return action;
	}

	const OafAction hotkeyAction = runBoundHotkeys(kHeld, kDown);
	if(hotkeyAction != OAF_ACTION_NONE) return hotkeyAction;

	u16 pressed = 0;
	if(g_oafConfig.inputRebinds)
		for(unsigned i = 0; i < 10; i++)
		{
			if(maps[i] == 0) continue;
			u32 sources = maps[i];
			if((sources & 0x3FFu) == 0)
				sources |= inputKey(i);
			if((kHeld & sources) != 0)
				pressed |= 1u<<i;
		}
	if(g_oafConfig.circlePadDpad)
	{
		if((kHeld & KEY_CPAD_RIGHT) ||
		   ((!g_oafConfig.inputRebinds || g_oafConfig.buttonMaps[4] == 0) && (kHeld & KEY_DRIGHT))) pressed |= 1u<<4;
		if((kHeld & KEY_CPAD_LEFT) ||
		   ((!g_oafConfig.inputRebinds || g_oafConfig.buttonMaps[5] == 0) && (kHeld & KEY_DLEFT)))  pressed |= 1u<<5;
		if((kHeld & KEY_CPAD_UP) ||
		   ((!g_oafConfig.inputRebinds || g_oafConfig.buttonMaps[6] == 0) && (kHeld & KEY_DUP)))    pressed |= 1u<<6;
		if((kHeld & KEY_CPAD_DOWN) ||
		   ((!g_oafConfig.inputRebinds || g_oafConfig.buttonMaps[7] == 0) && (kHeld & KEY_DDOWN)))  pressed |= 1u<<7;
	}
	LGY11_setInputState(pressed);

	CODEC_runHeadphoneDetection();
	updateBacklight();
	waitForEvent(g_frameReadyEvent);
	clearEvent(g_frameReadyEvent);

	return OAF_ACTION_NONE;
}

void oafFinish(void)
{
	rtcRestoreRealTime();

	// frameReadyEvent deleted by this function.
	OAF_videoExit();
	g_frameReadyEvent = 0;
	g_gameInputSelect = 0;
	g_menuOpen = false;
	g_guideOpen = false;
	g_guideTouchLock = false;
	g_confirmAction = 0;
	g_prevExtendedKeys = 0;
	g_rtcOffsetMinutes = 0;
	g_gameConfigPath[0] = '\0';
	g_guidePath[0] = '\0';
	g_preferredGuideName[0] = '\0';
	g_guideFileCount = 0;
	g_guideFileIndex = 0;
	unloadGuide();
	LGY11_deinit();
}
