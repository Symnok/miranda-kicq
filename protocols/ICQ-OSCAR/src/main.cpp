/*
Copyright (C) 2026 Miranda NG team

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation version 2
of the License.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#include "stdafx.h"

CMPlugin g_plugin;

PLUGININFOEX pluginInfoEx =
{
	sizeof(PLUGININFOEX),
	__PLUGIN_NAME,
	PLUGIN_MAKE_VERSION(__MAJOR_VERSION, __MINOR_VERSION, __RELEASE_NUM, __BUILD_NUM),
	__DESCRIPTION,
	__AUTHOR,
	__COPYRIGHT,
	__AUTHORWEB,
	UNICODE_AWARE,
	// {B3D47A21-6C58-4E9F-8A13-5D2E7C90F146}
	{ 0xb3d47a21, 0x6c58, 0x4e9f, { 0x8a, 0x13, 0x5d, 0x2e, 0x7c, 0x90, 0xf1, 0x46 } }
};

CMPlugin::CMPlugin() :
	ACCPROTOPLUGIN<CIcqProto>("ICQ-OSCAR", pluginInfoEx)
{
	SetUniqueId("UIN");
}

/////////////////////////////////////////////////////////////////////////////////////////

extern "C" __declspec(dllexport) const MUUID MirandaInterfaces[] = { MIID_PROTOCOL, MIID_LAST };

/////////////////////////////////////////////////////////////////////////////////////////

static IconItem iconList[] =
{
	{ LPGEN("Protocol icon"), "main", IDI_ICQOSCAR }
};

// KICQ and OSCAR-logon.chat accounts become ICQ-OSCAR accounts: an account keeps its settings and
// contacts under its own module, so only the base protocol changes. Takes effect on the next start.
static int g_iMoved = 0;

static void MoveOldAccounts()
{
	for (auto &pa : Accounts()) {
		if (!pa->szProtoName)
			continue;
		bool bLogon = !mir_strcmp(pa->szProtoName, "OSCAR-logon.chat");
		if (!bLogon && mir_strcmp(pa->szProtoName, "KICQ"))
			continue;

		db_set_s(0, pa->szModuleName, "AM_BaseProto", "ICQ-OSCAR");
		// OSCAR-logon.chat's default server was logon.chat, ours is kicq.ru: write it down
		if (bLogon && ptrA(db_get_sa(0, pa->szModuleName, "Server")) == nullptr)
			db_set_s(0, pa->szModuleName, "Server", "logon.chat");
		g_iMoved++;
	}
}

static int OnModulesLoaded(WPARAM, LPARAM)
{
	if (g_iMoved)
		MessageBoxW(nullptr,
			CMStringW(FORMAT, TranslateT("%d KICQ / OSCAR-logon.chat account(s) were moved to ICQ-OSCAR. Restart Miranda NG to use them; KICQ.dll and OSCAR-logon.chat.dll can then be removed from the Plugins folder."), g_iMoved),
			L"ICQ-OSCAR", MB_OK | MB_ICONINFORMATION);
	return 0;
}

int CMPlugin::Load()
{
	MoveOldAccounts();
	HookEvent(ME_SYSTEM_MODULESLOADED, OnModulesLoaded);
	registerIcon("Protocols/ICQ-OSCAR", iconList, "IcqOscar");
	return 0;
}
