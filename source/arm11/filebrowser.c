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

#include <stdlib.h>
#include <string.h>
#include "types.h"
#include "error_codes.h"
#include "fs.h"
#include "util.h"
#include "arm11/drivers/hid.h"
#include "arm11/fmt.h"
#include "drivers/gfx.h"


// Notes on these settings:
// MAX_ENT_BUF_SIZE should be big enough to hold the average file/dir name length * MAX_DIR_ENTRIES.
#define MAX_ENT_BUF_SIZE  (1024u * 196) // 196 KiB.
#define MAX_DIR_ENTRIES   (1000u)
#define DIR_READ_BLOCKS   (10u)
#define SCREEN_COLS       (53u - 1) // - 1 because the console inserts a newline after the last line otherwise.
#define SCREEN_ROWS       (24u)
#define LIST_FIRST_ROW    (7u)
#define LIST_ROWS         (14u)

#define ENT_TYPE_FILE  (0)
#define ENT_TYPE_DIR   (1)


typedef struct
{
	u32 num;                       // Total number of entries.
	char entBuf[MAX_ENT_BUF_SIZE]; // Format: char entryType; char name[X]; // null terminated.
	char *ptrs[MAX_DIR_ENTRIES];   // For fast sorting.
} DirList;



int dlistCompare(const void *a, const void *b)
{
	const char *entA = *(char**)a;
	const char *entB = *(char**)b;

	// Compare the entry type. Dirs have priority over files.
	if(*entA != *entB) return (int)*entB - *entA;

	// Compare the string.
	int res;
	do
	{
		res = *++entA - *++entB;
	} while(res == 0 && *entA != '\0' && *entB != '\0');

	return res;
}

static Result scanDir(const char *const path, DirList *const dList, const char *const filter)
{
	FILINFO *const fis = (FILINFO*)malloc(sizeof(FILINFO) * DIR_READ_BLOCKS);
	if(fis == NULL) return RES_OUT_OF_MEM;

	dList->num = 0;

	Result res;
	DHandle dh;
	if((res = fOpenDir(&dh, path)) == RES_OK)
	{
		u32 read;           // Number of entries read by fReadDir().
		u32 numEntries = 0; // Total number of processed entries.
		u32 entBufPos = 0;  // Entry buffer position/number of bytes used.
		const u32 filterLen = strlen(filter);
		do
		{
			if((res = fReadDir(dh, fis, DIR_READ_BLOCKS, &read)) != RES_OK) break;
			read = (read <= MAX_DIR_ENTRIES - numEntries ? read : MAX_DIR_ENTRIES - numEntries);

			for(u32 i = 0; i < read; i++)
			{
				const char entType = (fis[i].fattrib & AM_DIR ? ENT_TYPE_DIR : ENT_TYPE_FILE);
				const u32 nameLen = strlen(fis[i].fname);
				if(entType == ENT_TYPE_FILE)
				{
					if(nameLen <= filterLen || strcmp(filter, fis[i].fname + nameLen - filterLen) != 0
					   || fis[i].fname[0] == '.')
						continue;
				}

				// nameLen does not include the entry type and NULL termination.
				if(entBufPos + nameLen + 2 > MAX_ENT_BUF_SIZE) goto scanEnd;

				char *const entry = &dList->entBuf[entBufPos];
				*entry = entType;
				safeStrcpy(&entry[1], fis[i].fname, 256);
				dList->ptrs[numEntries++] = entry;
				entBufPos += nameLen + 2;
			}
		} while(read == DIR_READ_BLOCKS);

scanEnd:
		dList->num = numEntries;

		fCloseDir(dh);
	}

	free(fis);

	qsort(dList->ptrs, dList->num, sizeof(char*), dlistCompare);

	return res;
}

#define FB_BG         "\x1b[40m"
#define FB_PANEL      "\x1b[40m"
#define FB_PANEL_DARK "\x1b[40m"
#define FB_ACCENT     "\x1b[40m"
#define FB_GREEN      "\x1b[47m"
#define FB_YELLOW     "\x1b[36;1m"
#define FB_FG         "\x1b[37;1m"
#define FB_FG_DIM     "\x1b[36m"
#define FB_FG_DARK    "\x1b[22;30m"
#define FB_RESET      "\x1b[0m"

static void fbMove(const u32 row, const u32 col)
{
	ee_printf("\x1b[%lu;%luH", row, col);
}

static void fbFill(const u32 row, const char *const bg)
{
	fbMove(row, 1);
	ee_printf("%s", bg);
	for(u32 i = 0; i < SCREEN_COLS; i++) ee_printf(" ");
	ee_printf(FB_RESET);
}

static void fbCenter(const u32 row, const char *const fg, const char *const bg, const char *const text)
{
	u32 len = strlen(text);
	if(len > SCREEN_COLS) len = SCREEN_COLS;
	fbMove(row, (SCREEN_COLS - len) / 2 + 1);
	ee_printf("%s%s%.*s" FB_RESET, bg, fg, (int)len, text);
}

static void fbChip(const u32 row, const u32 col, const char *const bg, const char *const fg,
                   const char *const text)
{
	fbMove(row, col);
	ee_printf("%s%s %s " FB_RESET, bg, fg, text);
}

static char foldLatin1Ascii(const unsigned char c)
{
	if((c >= 0x80 && c <= 0x85) || c == 0x87) return (c == 0x87 ? 'C' : 'A');
	if(c >= 0x88 && c <= 0x8B) return 'E';
	if(c >= 0x8C && c <= 0x8F) return 'I';
	if(c == 0x91) return 'N';
	if(c >= 0x92 && c <= 0x96) return 'O';
	if(c >= 0x99 && c <= 0x9C) return 'U';
	if(c == 0x9D) return 'Y';
	if((c >= 0xA0 && c <= 0xA5) || c == 0xA7) return (c == 0xA7 ? 'c' : 'a');
	if(c >= 0xA8 && c <= 0xAB) return 'e';
	if(c >= 0xAC && c <= 0xAF) return 'i';
	if(c == 0xB1) return 'n';
	if(c >= 0xB2 && c <= 0xB6) return 'o';
	if(c >= 0xB9 && c <= 0xBC) return 'u';
	if(c == 0xBD || c == 0xBF) return 'y';
	return 0;
}

static void foldUtf8Ascii(char *const out, const size_t outSize, const char *const in)
{
	if(outSize == 0) return;

	size_t o = 0;
	for(size_t i = 0; in[i] != '\0' && o + 1 < outSize; i++)
	{
		const unsigned char c = (unsigned char)in[i];
		if(c < 0x80)
		{
			out[o++] = (c >= 32 && c < 127 ? (char)c : '?');
			continue;
		}

		if(c == 0xC3 && in[i + 1] != '\0')
		{
			const char repl = foldLatin1Ascii((unsigned char)in[++i]);
			if(repl != 0) out[o++] = repl;
			else          out[o++] = '?';
			continue;
		}

		if(c == 0xC2 && in[i + 1] != '\0')
		{
			i++;
			continue;
		}

		out[o++] = '?';
	}
	out[o] = '\0';
}

static void fbPathLine(const char *const path)
{
	char folded[512];
	foldUtf8Ascii(folded, sizeof(folded), path);

	char tmp[49];
	const u32 len = strlen(folded);
	if(len >= sizeof(tmp))
	{
		tmp[0] = '.';
		tmp[1] = '.';
		tmp[2] = '.';
		safeStrcpy(tmp + 3, folded + len - (sizeof(tmp) - 4), sizeof(tmp) - 3);
	}
	else safeStrcpy(tmp, folded, sizeof(tmp));

	fbFill(5, FB_PANEL);
	fbMove(5, 3);
	ee_printf(FB_PANEL FB_FG_DIM "PATH " FB_FG "%-44.44s" FB_RESET, tmp);
}

static void fbDrawShell(const char *const path, const bool selectFolder)
{
	ee_printf("\x1b[2J");
	for(u32 row = 1; row <= SCREEN_ROWS; row++) fbFill(row, FB_BG);

	fbFill(1, FB_PANEL_DARK);
	fbFill(2, FB_PANEL_DARK);
	fbFill(3, FB_ACCENT);
	fbCenter(1, FB_FG_DIM, FB_PANEL_DARK, "OPEN AGB FIRM");
	fbCenter(2, FB_FG, FB_PANEL_DARK, selectFolder ? "CHOOSE START FOLDER" : "CHOOSE GAME PAK");
	fbCenter(3, FB_FG_DIM, FB_ACCENT, "--------------------------------");
	fbChip(4, 3, FB_PANEL_DARK, FB_FG_DIM, "[A] OPEN");
	fbChip(4, 14, FB_PANEL_DARK, FB_FG_DIM, "[B] BACK");
	if(selectFolder) fbChip(4, 25, FB_PANEL_DARK, FB_FG_DIM, "[START] CHOOSE FOLDER");
	else             fbChip(4, 25, FB_PANEL_DARK, FB_FG_DIM, "GBA FILES ONLY");
	fbPathLine(path);

	fbFill(22, FB_PANEL_DARK);
	fbFill(23, FB_PANEL_DARK);
	fbCenter(22, FB_FG_DIM, FB_PANEL_DARK, "D-PAD MOVE    LEFT/RIGHT PAGE");
	fbCenter(23, FB_FG_DIM, FB_PANEL_DARK, "--------------------------------");
}

static void fbPrintRow(const u32 row, const bool selected, const char type, const char *const name)
{
	const char *const bg = selected ? FB_GREEN : (row & 1 ? FB_PANEL : FB_BG);
	const char *const fg = selected ? FB_FG_DARK : (type == ENT_TYPE_DIR ? FB_YELLOW : FB_FG);
	char folded[64];
	char buf[64];
	foldUtf8Ascii(folded, sizeof(folded), name);
	ee_snprintf(buf, sizeof(buf), "%s %-40.40s", type == ENT_TYPE_DIR ? "[DIR]" : " GBA ", folded);

	fbFill(row, bg);
	fbMove(row, 3);
	ee_printf("%s%s%c %-46.46s" FB_RESET, bg, fg, selected ? '>' : ' ', buf);
}

static void showDirList(const DirList *const dList, const u32 start, const s32 cursor, const char *const curDir,
                        const bool selectFolder)
{
	fbDrawShell(curDir, selectFolder);

	const u32 listLength = (dList->num - start > LIST_ROWS ? start + LIST_ROWS : dList->num);
	for(u32 i = start; i < listLength; i++)
		fbPrintRow(LIST_FIRST_ROW + i - start, (s32)i == cursor, *dList->ptrs[i], &dList->ptrs[i][1]);

	if(dList->num == 0)
		fbCenter(13, FB_FG_DIM, FB_BG, selectFolder ? "EMPTY FOLDER - START ACCEPTS IT" : "NO GBA FILES HERE");

	GFX_flushBuffers();
}

Result browseFilesEx(const char *const basePath, char selected[512], const bool selectFolder)
{
	if(basePath == NULL || selected == NULL) return RES_INVALID_ARG;
	// TODO: Check if the base path is empty.

	char *curDir = (char*)malloc(512);
	if(curDir == NULL) return RES_OUT_OF_MEM;
	safeStrcpy(curDir, basePath, 512);

	DirList *const dList = (DirList*)malloc(sizeof(DirList));
	if(dList == NULL) return RES_OUT_OF_MEM;

	Result res;
	if((res = scanDir(curDir, dList, ".gba")) != RES_OK) goto end;

	s32 cursorPos = 0; // Within the entire list.
	u32 windowPos = 0; // Window start position within the list.
	showDirList(dList, windowPos, cursorPos, curDir, selectFolder);
	while(1)
	{
		u32 kDown;
		do
		{
			GFX_waitForVBlank0();

			hidScanInput();
			if(hidGetExtraKeys(0) & (KEY_POWER_HELD | KEY_POWER)) goto end;
			kDown = hidKeysDown();
		} while(kDown == 0);

		const s32 oldCursorPos = cursorPos;
		const u32 oldWindowPos = windowPos;
		bool fullRedraw = false;
		const u32 num = dList->num;
		if(num != 0)
		{
			if(kDown & KEY_DRIGHT)
			{
				cursorPos += LIST_ROWS;
				if((u32)cursorPos > num) cursorPos = num - 1;
			}
			if(kDown & KEY_DLEFT)
			{
				cursorPos -= LIST_ROWS;
				if(cursorPos < -1) cursorPos = 0;
			}
			if(kDown & KEY_DUP)    cursorPos -= 1;
			if(kDown & KEY_DDOWN)  cursorPos += 1;
		}

		if(cursorPos < 0)              cursorPos = num - 1; // Wrap to end of list.
		if((u32)cursorPos > (num - 1)) cursorPos = 0;       // Wrap to start of list.

		if((u32)cursorPos < windowPos)
		{
			windowPos = cursorPos;
		}
		if((u32)cursorPos >= windowPos + LIST_ROWS)
		{
			windowPos = cursorPos - (LIST_ROWS - 1);
		}

		if(selectFolder && (kDown & KEY_START))
		{
			safeStrcpy(selected, curDir, 512);
			break;
		}

		if(kDown & (KEY_A | KEY_B))
		{
			u32 pathLen = strlen(curDir);

			if(kDown & KEY_A && num != 0)
			{
				// TODO: !!! Insecure !!!
				if(curDir[pathLen - 1] != '/') curDir[pathLen++] = '/';
				safeStrcpy(curDir + pathLen, &dList->ptrs[cursorPos][1], 256);

				if(*dList->ptrs[cursorPos] == ENT_TYPE_FILE)
				{
					safeStrcpy(selected, curDir, 512);
					break;
				}
			}
			if(kDown & KEY_B)
			{
				char *tmpPathPtr = curDir + pathLen;
				while(*--tmpPathPtr != '/');
				if(*(tmpPathPtr - 1) == ':') tmpPathPtr++;
				*tmpPathPtr = '\0';
			}

			if((res = scanDir(curDir, dList, ".gba")) != RES_OK) break;
			cursorPos = 0;
			windowPos = 0;
			fullRedraw = true;
		}

		if(fullRedraw || oldWindowPos != windowPos)
		{
			showDirList(dList, windowPos, cursorPos, curDir, selectFolder);
		}
		else if(oldCursorPos != cursorPos && num != 0)
		{
			fbPrintRow(LIST_FIRST_ROW + oldCursorPos - windowPos, false,
			           *dList->ptrs[oldCursorPos], &dList->ptrs[oldCursorPos][1]);
			fbPrintRow(LIST_FIRST_ROW + cursorPos - windowPos, true,
			           *dList->ptrs[cursorPos], &dList->ptrs[cursorPos][1]);
			GFX_flushBuffers();
		}
	}

end:
	free(dList);
	free(curDir);

	// Clear screen.
	ee_printf("\x1b[2J");

	return res;
}

Result browseFiles(const char *const basePath, char selected[512])
{
	return browseFilesEx(basePath, selected, false);
}
