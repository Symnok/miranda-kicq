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

class CMrimAccountDlg : public CMrimDlgBase
{
	CCtrlEdit edtEmail, edtPassword, edtServer, edtPort, edtGroup;
	CCtrlCombo cmbService;

	// A profile fills the server in and locks it; "Other MRIM server" leaves it to the user.
	void ShowService(bool bFill)
	{
		int idx = cmbService.GetCurSel();
		if (idx < 0 || idx >= g_serviceCount)
			return;

		const MrimService &s = g_services[idx];
		bool bCustom = s.server[0] == 0;
		if (!bCustom && bFill) {
			edtServer.SetTextA(s.server);
			edtPort.SetInt(s.port);
		}
		edtServer.Enable(bCustom);
		edtPort.Enable(bCustom);
	}

	void onSelChange_Service(CCtrlCombo *)
	{
		ShowService(true);
		NotifyChange();
	}

public:
	CMrimAccountDlg(CMrimProto *ppro, int iDlgId) :
		CMrimDlgBase(ppro, iDlgId),
		edtEmail(this, IDC_EMAIL),
		edtPassword(this, IDC_PASSWORD),
		edtServer(this, IDC_SERVER),
		edtPort(this, IDC_PORT),
		edtGroup(this, IDC_GROUP),
		cmbService(this, IDC_SERVICE)
	{
		cmbService.OnSelChanged = Callback(this, &CMrimAccountDlg::onSelChange_Service);

		CreateLink(edtEmail, "e-mail", L"");
		CreateLink(edtPassword, "Password", L"");
		CreateLink(edtServer, ppro->m_wszServer);
		CreateLink(edtPort, ppro->m_iPort);
		CreateLink(edtGroup, ppro->m_wszDefaultGroup);
	}

	bool OnInitDialog() override
	{
		CMStringA szKey(m_proto->ServiceKey());
		for (int i = 0; i < g_serviceCount; i++) {
			cmbService.AddString(TranslateW(g_services[i].name), i);
			if (szKey == g_services[i].key)
				cmbService.SetCurSel(i);
		}
		if (cmbService.GetCurSel() < 0)
			cmbService.SetCurSel(g_serviceCount - 1);
		ShowService(true);
		return true;
	}

	bool OnApply() override
	{
		// the login itself is normalized when it is sent ("Name" -> "name@mail.ru")
		int idx = cmbService.GetCurSel();
		if (idx < 0 || idx >= g_serviceCount)
			return true;

		const MrimService &s = g_services[idx];
		m_proto->setString("Service", s.key);
		if (s.server[0]) {
			m_proto->m_wszServer = _A2T(s.server);
			m_proto->m_iPort = s.port;
		}
		return true;
	}
};

MWindow CMrimProto::OnCreateAccMgrUI(MWindow hwndParent)
{
	auto *pDlg = new CMrimAccountDlg(this, IDD_ACCMGRUI);
	pDlg->SetParent(hwndParent);
	pDlg->Show();
	return pDlg->GetHwnd();
}

int CMrimProto::OnOptionsInit(WPARAM wParam, LPARAM)
{
	OPTIONSDIALOGPAGE odp = {};
	odp.flags = ODPF_UNICODE;
	odp.szGroup.w = LPGENW("Network");
	odp.szTitle.w = m_tszUserName;
	odp.position = 1;
	odp.pDialog = new CMrimAccountDlg(this, IDD_OPTIONS);
	g_plugin.addOptions(wParam, &odp);
	return 0;
}
