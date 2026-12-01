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

CMrimProto::CMrimProto(const char *szModuleName, const wchar_t *wszUserName) :
	PROTO<CMrimProto>(szModuleName, wszUserName),
	m_wszServer(this, "Server", L"45.8.230.209"),
	m_iPort(this, "Port", MRIM_DEFAULT_PORT),
	m_wszDefaultGroup(this, "DefaultGroup", L"General")
{
	NETLIBUSER nlu = {};
	nlu.flags = NUF_OUTGOING | NUF_UNICODE;
	nlu.szSettingsModule = m_szModuleName;
	nlu.szDescriptiveName.w = m_tszUserName;
	m_hNetlibUser = Netlib_RegisterUser(&nlu);

	HookProtoEvent(ME_OPT_INITIALISE, &CMrimProto::OnOptionsInit);
	HookProtoEvent(ME_DB_CONTACT_SETTINGCHANGED, &CMrimProto::OnSettingChanged);
	HookProtoEvent(ME_CLIST_GROUPCHANGE, &CMrimProto::OnGroupChange);
}

CMrimProto::~CMrimProto()
{}

void CMrimProto::OnModulesLoaded()
{
	// statuses are not kept between sessions
	setAllContactStatuses(ID_STATUS_OFFLINE);
}

void CMrimProto::OnShutdown()
{
	m_bTerminated = true;
	ShutdownSession();
	FtCancelAll();
}

/////////////////////////////////////////////////////////////////////////////////////////
// services (OpenMRIM's MrimNetwork presets)

const MrimService g_services[] =
{
	{ "pirog",   LPGENW("PirogProd (45.8.230.209)"), "45.8.230.209",   MRIM_DEFAULT_PORT },
	// redirector on 2042 -> 103.71.21.140:2041
	{ "mrimsu",  LPGENW("MRIM.SU (mrim.su)"),        "mrim.su",        MRIM_DEFAULT_PORT },
	// no contact groups there, old short status packets, database contact ids
	{ "kicqsu",  LPGENW("KICQ.SU (89.110.120.112)"), "89.110.120.112", MRIM_DEFAULT_PORT },
	{ "custom",  LPGENW("Other MRIM server"),        "",               MRIM_DEFAULT_PORT },
};
const int g_serviceCount = _countof(g_services);

CMStringA CMrimProto::ServiceKey()
{
	CMStringA szKey(getMStringA("Service"));
	if (!szKey.IsEmpty())
		return szKey;

	T2Utf szServer(m_wszServer);
	for (int i = 0; i < g_serviceCount - 1; i++)
		if (!mir_strcmpi(szServer, g_services[i].server))
			return g_services[i].key;
	return mir_strlen(szServer) ? "custom" : "pirog";
}

const MrimService* CMrimProto::Service()
{
	CMStringA szKey(ServiceKey());
	for (int i = 0; i < g_serviceCount - 1; i++)
		if (szKey == g_services[i].key)
			return &g_services[i];
	return nullptr;
}

// a profile is authoritative: its server is used whatever the account has stored
CMStringA CMrimProto::ServerHost()
{
	if (auto *pService = Service())
		return pService->server;
	CMStringA szServer(T2Utf(m_wszServer).get());
	szServer.Trim();
	return szServer;
}

int CMrimProto::ServerPort()
{
	if (auto *pService = Service())
		return pService->port;
	return (m_iPort > 0 && m_iPort <= 65535) ? (int)m_iPort : MRIM_DEFAULT_PORT;
}

/////////////////////////////////////////////////////////////////////////////////////////
// contacts

MCONTACT CMrimProto::FindContact(const char *email)
{
	for (auto &hContact : AccContacts())
		if (!mir_strcmpi(getMStringA(hContact, "e-mail"), email))
			return hContact;
	return 0;
}

MCONTACT CMrimProto::CreateContact(const char *email, bool bTemporary)
{
	MCONTACT hContact = FindContact(email);
	if (hContact)
		return hContact;

	hContact = db_add_contact(m_szModuleName, bTemporary ? DBAC_NOTINLIST : 0);
	setString(hContact, "e-mail", MrimText::normalize(email));
	setWord(hContact, "Status", ID_STATUS_OFFLINE);
	return hContact;
}

int CMrimProto::FindGroupIndex(const wchar_t *name)
{
	mir_cslock lck(m_csRoster);
	for (auto &g : m_groups)
		if (!mir_wstrcmpi(g.name, name))
			return g.index;
	return -1;
}

CMStringW CMrimProto::ContactGroupName(MCONTACT hContact)
{
	ptrW wszGroup(Clist_GetGroup(hContact));
	if (mir_wstrlen(wszGroup))
		return CMStringW(wszGroup.get());
	return CMStringW((wchar_t *)m_wszDefaultGroup);
}

CMStringW CMrimProto::ContactNick(MCONTACT hContact, const char *email)
{
	CMStringW wszNick(db_get_wsm(hContact, "CList", "MyHandle"));
	if (wszNick.IsEmpty())
		wszNick = getMStringW(hContact, "Nick");
	if (wszNick.IsEmpty())
		wszNick = _A2T(email).get();
	return wszNick;
}

void CMrimProto::SendAddContact(MCONTACT hContact, int groupIndex)
{
	CMStringA email(MrimText::normalize(getMStringA(hContact, "e-mail").c_str()));
	MrimWriter w;
	w.u32(CONTACT_FLAG_UNICODE_NAME).u32(groupIndex);
	w.lpsA(email).lpsW(ContactNick(hContact, email));
	w.lpsA("");                              // phones
	w.lps(MrimText::authBlob(L""));         // the server passes it on as an authorization request
	w.u32(0);

	MrimPending p;
	p.kind = MrimPending::ADD;
	p.email = email;
	p.hContact = hContact;
	Send(MRIM_CS_ADD_CONTACT, w.data(), &p);
}

bool CMrimProto::SendModify(MCONTACT hContact, int groupIndex, uint32_t extraFlags)
{
	CMStringA email(MrimText::normalize(getMStringA(hContact, "e-mail").c_str()));
	int id;
	uint32_t flags;
	{
		mir_cslock lck(m_csRoster);
		auto it = m_contacts.find(email.c_str());
		if (it == m_contacts.end()) {
			debugLogA("modify %s: not on the server's list", email.c_str());
			return false;
		}
		id = it->second.id;
		flags = (it->second.flags & (CONTACT_FLAG_INVISIBLE | CONTACT_FLAG_VISIBLE | CONTACT_FLAG_IGNORE)) | CONTACT_FLAG_UNICODE_NAME | extraFlags;
		if (groupIndex < 0)
			groupIndex = it->second.group;
		it->second.group = groupIndex;
		if (extraFlags & CONTACT_FLAG_REMOVED)
			m_contacts.erase(it);
	}

	MrimWriter w;
	w.u32(id).u32(flags).u32(groupIndex);
	w.lpsA(email).lpsW(ContactNick(hContact, email));
	w.lpsA(""); // phones

	MrimPending p;
	p.kind = MrimPending::MODIFY;
	p.email = email;
	p.hContact = hContact;
	p.body = w.data();
	Send(MRIM_CS_MODIFY_CONTACT, w.data(), &p);
	return true;
}

// puts a contact into its clist group on the server: added (bMove = false) or moved there.
// A group the server does not have is made first.
void CMrimProto::PlaceContact(MCONTACT hContact, bool bMove)
{
	CMStringW wszGroup(ContactGroupName(hContact));

	bool bNoGroups;
	{
		mir_cslock lck(m_csRoster);
		bNoGroups = m_bNoServerGroups;
	}
	if (bNoGroups) {
		// such a server (kicq.su) has no groups and refuses to make one, but takes index 0
		if (!bMove)
			SendAddContact(hContact, 0);
		return;
	}

	int idx = FindGroupIndex(wszGroup);
	if (idx >= 0) {
		if (bMove)
			SendModify(hContact, idx, 0);
		else
			SendAddContact(hContact, idx);
		return;
	}

	bool bFirst;
	{
		mir_cslock lck(m_csRoster);
		auto &list = m_waiting[wszGroup.c_str()];
		bFirst = list.empty();
		list.push_back({ hContact, bMove });
	}
	if (!bFirst)
		return; // the group is being made already

	MrimWriter w;
	w.u32(CONTACT_FLAG_GROUP | CONTACT_FLAG_UNICODE_NAME).u32(0);
	// Miranda's MRA sent the name in the nick field; mrim-docs reads it from the contact field. Both carry it.
	w.lps1251(wszGroup).lpsW(wszGroup);
	w.lpsA("").lpsA("").u32(0);

	MrimPending p;
	p.kind = MrimPending::ADDGROUP;
	p.name = wszGroup;
	Send(MRIM_CS_ADD_CONTACT, w.data(), &p);
}

/////////////////////////////////////////////////////////////////////////////////////////
// statuses

struct MrimStatus
{
	uint32_t status;
	const char *uri;
	const wchar_t *title;
};

static MrimStatus mrimStatus(int iStatus)
{
	switch (iStatus) {
	case ID_STATUS_INVISIBLE:
		return { MRIM_STATUS_ONLINE | MRIM_STATUS_FLAG_INVISIBLE, "STATUS_INVISIBLE", L"\x041D\x0435\x0432\x0438\x0434\x0438\x043C\x044B\x0439" };
	case ID_STATUS_AWAY:
	case ID_STATUS_NA:
		return { MRIM_STATUS_AWAY, "STATUS_AWAY", L"\x041E\x0442\x043E\x0448\x0435\x043B" };
	case ID_STATUS_DND:
	case ID_STATUS_OCCUPIED:
		return { MRIM_STATUS_USER_DEFINED, "status_dnd", L"\x041D\x0435 \x0431\x0435\x0441\x043F\x043E\x043A\x043E\x0438\x0442\x044C" };
	case ID_STATUS_FREECHAT:
		return { MRIM_STATUS_USER_DEFINED, "status_chat", L"\x0413\x043E\x0442\x043E\x0432 \x043F\x043E\x0431\x043E\x043B\x0442\x0430\x0442\x044C" };
	}
	return { MRIM_STATUS_ONLINE, "STATUS_ONLINE", L"\x041E\x043D\x043B\x0430\x0439\x043D" };
}

CMStringW CMrimProto::GetOwnAwayText()
{
	char szSetting[40];
	mir_snprintf(szSetting, "AwayMsg%d", m_iStatus);
	return getMStringW(szSetting);
}

void CMrimProto::SendLogin()
{
	MrimStatus st = mrimStatus(m_iDesiredStatus);
	CMStringA szVersion(FORMAT, "%d.%d.%d", __MAJOR_VERSION, __MINOR_VERSION, __RELEASE_NUM);

	MrimWriter w;
	w.lpsA(m_szLogin);
	w.lps(MrimText::toCp1251(getMStringW("Password")));
	w.u32(st.status).lpsA(st.uri).lpsW(st.title);
	char szSetting[40];
	mir_snprintf(szSetting, "AwayMsg%d", m_iDesiredStatus);
	w.lpsW(getMStringW(szSetting));
	w.u32(MRIM_FEATURES);
	w.lpsA(CMStringA(FORMAT, "client=\"magent\" name=\"Miranda NG\" title=\"Miranda NG MRIM\" version=\"%s\" protocol=\"1.21\"", szVersion.c_str()));
	w.lpsA("ru").lpsA("").lpsA("");
	w.lpsA("Miranda NG MRIM " + szVersion);
	Send(MRIM_CS_LOGIN2, w.data());
}

void CMrimProto::SendChangeStatus()
{
	MrimStatus st = mrimStatus(m_iStatus);
	MrimWriter w;
	w.u32(st.status).lpsA(st.uri).lpsW(st.title).lpsW(GetOwnAwayText()).u32(MRIM_FEATURES);
	Send(MRIM_CS_CHANGE_STATUS, w.data());
}

int CMrimProto::SetStatus(int iNewStatus)
{
	debugLogA("SetStatus %d (current %d)", iNewStatus, m_iStatus);

	// MRIM has away, "do not disturb" and "free for chat"; the others are shown as the nearest one
	switch (iNewStatus) {
	case ID_STATUS_NA: iNewStatus = ID_STATUS_AWAY; break;
	case ID_STATUS_OCCUPIED: iNewStatus = ID_STATUS_DND; break;
	}
	if (iNewStatus != ID_STATUS_OFFLINE && !(GetCaps(PFLAGNUM_2) & Proto_Status2Flag(iNewStatus)))
		iNewStatus = ID_STATUS_ONLINE;

	int iOldStatus = m_iStatus;
	m_iDesiredStatus = iNewStatus;

	if (iNewStatus == ID_STATUS_OFFLINE) {
		ShutdownSession();
		if (!m_bOnline && !IsStatusConnecting(m_iStatus) && m_iStatus != ID_STATUS_OFFLINE) {
			m_iStatus = ID_STATUS_OFFLINE;
			ProtoBroadcastAck(0, ACKTYPE_STATUS, ACKRESULT_SUCCESS, (HANDLE)iOldStatus, m_iStatus);
		}
		return 0;
	}

	if (m_bOnline) {
		m_iStatus = iNewStatus;
		SendChangeStatus();
		ProtoBroadcastAck(0, ACKTYPE_STATUS, ACKRESULT_SUCCESS, (HANDLE)iOldStatus, m_iStatus);
		return 0;
	}

	if (IsStatusConnecting(m_iStatus))
		return 0;

	if (getMStringW("e-mail").IsEmpty() || getMStringW("Password").IsEmpty()) {
		ProtoBroadcastAck(0, ACKTYPE_LOGIN, ACKRESULT_FAILED, nullptr, LOGINERR_BADUSERID);
		return 0;
	}

	m_bTerminated = false;
	m_iStatus = ID_STATUS_CONNECTING;
	ProtoBroadcastAck(0, ACKTYPE_STATUS, ACKRESULT_SUCCESS, (HANDLE)iOldStatus, m_iStatus);
	ForkThread(&CMrimProto::ServerThread);
	return 0;
}

int CMrimProto::SetAwayMsg(int iStatus, const wchar_t *msg)
{
	char szSetting[40];
	mir_snprintf(szSetting, "AwayMsg%d", iStatus);
	setWString(szSetting, msg ? msg : L"");

	if (m_bOnline && iStatus == m_iStatus)
		SendChangeStatus();
	return 0;
}

void __cdecl CMrimProto::GetAwayMsgThread(void *param)
{
	// the server sends the text with the presence, so it is already known
	MCONTACT hContact = (UINT_PTR)param;
	CMStringW wszMsg(db_get_wsm(hContact, "CList", "StatusMsg"));
	ProtoBroadcastAck(hContact, ACKTYPE_AWAYMSG, ACKRESULT_SUCCESS, (HANDLE)1, (LPARAM)wszMsg.c_str());
}

HANDLE CMrimProto::GetAwayMsg(MCONTACT hContact)
{
	ForkThread(&CMrimProto::GetAwayMsgThread, (void *)hContact);
	return (HANDLE)1;
}

/////////////////////////////////////////////////////////////////////////////////////////
// capabilities

INT_PTR CMrimProto::GetCaps(int type, MCONTACT)
{
	switch (type) {
	case PFLAGNUM_1:
		return PF1_IM | PF1_FILE | PF1_SERVERCLIST | PF1_AUTHREQ | PF1_BASICSEARCH | PF1_SEARCHBYEMAIL | PF1_SEARCHBYNAME
			| PF1_ADDSEARCHRES | PF1_MODEMSGRECV | PF1_MODEMSGSEND | PF1_USERIDISEMAIL;

	case PFLAGNUM_2:
		return PF2_ONLINE | PF2_SHORTAWAY | PF2_HEAVYDND | PF2_FREECHAT | PF2_INVISIBLE;

	case PFLAGNUM_3:
		return PF2_ONLINE | PF2_SHORTAWAY | PF2_HEAVYDND | PF2_FREECHAT;

	case PFLAGNUM_4:
		return PF4_SUPPORTTYPING | PF4_IMSENDOFFLINE;

	case PFLAG_UNIQUEIDTEXT:
		return (INT_PTR)TranslateT("E-mail");

	case PFLAG_MAXLENOFMESSAGE:
		return 32000;
	}
	return 0;
}

/////////////////////////////////////////////////////////////////////////////////////////
// messaging

int CMrimProto::SendMsg(MCONTACT hContact, MEVENT, const char *pszSrc)
{
	CMStringA email(MrimText::normalize(getMStringA(hContact, "e-mail").c_str()));
	int seq = InterlockedIncrement((long *)&m_msgSeq);
	if (!m_bOnline || email.IsEmpty()) {
		ProtoBroadcastAsync(hContact, ACKTYPE_MESSAGE, ACKRESULT_FAILED, (HANDLE)seq, (LPARAM)TranslateT("You are offline"));
		return seq;
	}

	CMStringW text(Utf2T(pszSrc).get());
	text.Replace(L"\r\n", L"\n");
	text.Replace(L"\n", L"\r\n");

	MrimWriter w;
	w.u32(0).lpsA(email).lpsW(text).lpsA(""); // no RTF

	MrimPending p;
	p.kind = MrimPending::MSG;
	p.email = email;
	p.hContact = hContact;
	p.msgSeq = seq;
	if (!Send(MRIM_CS_MESSAGE, w.data(), &p))
		ProtoBroadcastAsync(hContact, ACKTYPE_MESSAGE, ACKRESULT_FAILED, (HANDLE)seq, (LPARAM)TranslateT("You are offline"));
	return seq;
}

int CMrimProto::UserIsTyping(MCONTACT hContact, int type)
{
	// MRIM has no "stopped typing": the other side shows it for a while
	if (!m_bOnline || type != PROTOTYPE_SELFTYPING_ON || m_iStatus == ID_STATUS_INVISIBLE)
		return 0;

	CMStringA email(MrimText::normalize(getMStringA(hContact, "e-mail").c_str()));
	if (email.IsEmpty())
		return 0;

	MrimWriter w;
	w.u32(MESSAGE_FLAG_NOTIFY).lpsA(email).lpsW(L" ").lpsA("");
	Send(MRIM_CS_MESSAGE, w.data());
	return 0;
}

/////////////////////////////////////////////////////////////////////////////////////////
// roster edits

MCONTACT CMrimProto::AddToList(int flags, PROTOSEARCHRESULT *psr)
{
	CMStringA email;
	if (psr->id.w)
		email = (psr->flags & PSR_UNICODE) ? MrimText::normalize(psr->id.w) : MrimText::normalize(psr->id.a);
	else if (psr->email.w)
		email = (psr->flags & PSR_UNICODE) ? MrimText::normalize(psr->email.w) : MrimText::normalize(psr->email.a);
	if (email.IsEmpty())
		return 0;

	bool bTemporary = (flags & PALF_TEMPORARY) != 0;
	MCONTACT hContact = CreateContact(email, bTemporary);
	if (psr->nick.w && getMStringW(hContact, "Nick").IsEmpty()) {
		if (psr->flags & PSR_UNICODE)
			setWString(hContact, "Nick", psr->nick.w);
		else
			setString(hContact, "Nick", psr->nick.a);
	}

	if (!bTemporary) {
		Contact::PutOnList(hContact);
		Contact::Hide(hContact, false);

		bool bKnown;
		{
			mir_cslock lck(m_csRoster);
			bKnown = m_contacts.find(email.c_str()) != m_contacts.end();
		}
		if (m_bOnline && !bKnown)
			PlaceContact(hContact, false);
	}
	return hContact;
}

MCONTACT CMrimProto::AddToListByEvent(int flags, int, MEVENT hDbEvent)
{
	DB::EventInfo dbei(hDbEvent);
	if (!dbei || mir_strcmp(dbei.szModule, m_szModuleName))
		return 0;
	if (dbei.eventType != EVENTTYPE_AUTHREQUEST && dbei.eventType != EVENTTYPE_ADDED)
		return 0;

	MCONTACT hContact = DbGetAuthEventContact(&dbei);
	if (hContact == 0)
		return 0;

	CMStringW wszEmail(getMStringW(hContact, "e-mail"));
	PROTOSEARCHRESULT psr = {};
	psr.cbSize = sizeof(psr);
	psr.flags = PSR_UNICODE;
	psr.id.w = wszEmail.GetBuffer();
	return AddToList(flags, &psr);
}

bool CMrimProto::OnContactDeleted(MCONTACT hContact, uint32_t flags)
{
	if (!(flags & CDF_DEL_CONTACT) || !m_bOnline)
		return true;

	SendModify(hContact, -1, CONTACT_FLAG_REMOVED);
	return true;
}

// renames a contact on the server when its clist name changes
int CMrimProto::OnSettingChanged(WPARAM hContact, LPARAM lParam)
{
	auto *cws = (DBCONTACTWRITESETTING *)lParam;
	if (hContact == 0 || !m_bOnline || mir_strcmp(cws->szModule, "CList") || mir_strcmp(cws->szSetting, "MyHandle"))
		return 0;
	if (mir_strcmp(Proto_GetBaseAccountName(hContact), m_szModuleName))
		return 0;

	CMStringA email(MrimText::normalize(getMStringA(hContact, "e-mail").c_str()));
	CMStringW wszNick(ContactNick(hContact, email));
	{
		mir_cslock lck(m_csRoster);
		auto it = m_contacts.find(email.c_str());
		if (it == m_contacts.end() || it->second.nick == wszNick)
			return 0; // not on the server, or the change came from it
		it->second.nick = wszNick;
	}

	SendModify(hContact, -1, 0);
	return 0;
}

// moves a contact between server groups when it is dragged to another clist group
int CMrimProto::OnGroupChange(WPARAM hContact, LPARAM lParam)
{
	auto *pParam = (CLISTGROUPCHANGE *)lParam;
	if (hContact == 0 || !m_bOnline || pParam->pszNewName == nullptr)
		return 0;
	if (mir_strcmp(Proto_GetBaseAccountName(hContact), m_szModuleName))
		return 0;

	CMStringA email(MrimText::normalize(getMStringA(hContact, "e-mail").c_str()));
	int idx = FindGroupIndex(pParam->pszNewName);
	{
		mir_cslock lck(m_csRoster);
		auto it = m_contacts.find(email.c_str());
		if (it == m_contacts.end() || m_bNoServerGroups)
			return 0;
		if (idx >= 0 && it->second.group == idx)
			return 0; // the change came from the server
	}

	PlaceContact(hContact, true);
	return 0;
}

/////////////////////////////////////////////////////////////////////////////////////////
// authorization

void CMrimProto::SendAuthRequest(const char *email, const wchar_t *reason)
{
	MrimWriter w;
	w.u32(MESSAGE_FLAG_AUTHORIZE).lpsA(email).lps(MrimText::authBlob(reason)).lpsA("");
	Send(MRIM_CS_MESSAGE, w.data());
}

int CMrimProto::AuthRecv(MCONTACT, DB::EventInfo &dbei)
{
	return Proto_AuthRecv(m_szModuleName, dbei);
}

int CMrimProto::AuthRequest(MCONTACT hContact, const wchar_t *szMessage)
{
	CMStringA email(MrimText::normalize(getMStringA(hContact, "e-mail").c_str()));
	if (!m_bOnline || email.IsEmpty())
		return 1;

	SendAuthRequest(email, szMessage);
	return 0;
}

static MCONTACT AuthEventContact(const char *szModule, MEVENT hDbEvent)
{
	DB::EventInfo dbei(hDbEvent);
	if (!dbei || mir_strcmp(dbei.szModule, szModule) || dbei.eventType != EVENTTYPE_AUTHREQUEST)
		return 0;
	return DbGetAuthEventContact(&dbei);
}

int CMrimProto::Authorize(MEVENT hDbEvent)
{
	MCONTACT hContact = AuthEventContact(m_szModuleName, hDbEvent);
	CMStringA email(hContact ? MrimText::normalize(getMStringA(hContact, "e-mail").c_str()) : CMStringA());
	if (!m_bOnline || email.IsEmpty())
		return 1;

	MrimWriter w;
	w.lpsA(email);
	Send(MRIM_CS_AUTHORIZE, w.data());
	return 0;
}

int CMrimProto::AuthDeny(MEVENT, const wchar_t *)
{
	return 0; // MRIM has no "deny": the request is simply not granted
}

/////////////////////////////////////////////////////////////////////////////////////////
// directory search & user details (WP_REQUEST / ANKETA_INFO)
// Names go as CP1251: mrim-server matches nothing for UTF-16. The same query again within
// two minutes gives the next 50 rows.

HANDLE CMrimProto::StartSearch(MrimWriter &w)
{
	if (!m_bOnline)
		return nullptr;

	static long searchId = 0;
	HANDLE hSearch = (HANDLE)(INT_PTR)InterlockedIncrement(&searchId);

	MrimPending p;
	p.kind = MrimPending::SEARCH;
	p.hSearch = hSearch;
	return Send(MRIM_CS_WP_REQUEST, w.data(), &p) ? hSearch : nullptr;
}

static void writeEmailQuery(MrimWriter &w, const CMStringA &email)
{
	int at = email.Find('@');
	w.u32(0).lpsA(email.Left(at));
	w.u32(1).lpsA(email.Mid(at + 1));
}

HANDLE CMrimProto::SearchBasic(const wchar_t *id)
{
	CMStringA email(MrimText::normalize(id));
	if (email.IsEmpty())
		return nullptr;

	MrimWriter w;
	writeEmailQuery(w, email);
	return StartSearch(w);
}

HANDLE CMrimProto::SearchByEmail(const wchar_t *email)
{
	return SearchBasic(email);
}

HANDLE CMrimProto::SearchByName(const wchar_t *nick, const wchar_t *firstName, const wchar_t *lastName)
{
	MrimWriter w;
	const wchar_t *names[] = { nick, firstName, lastName };
	bool bAny = false;
	for (int i = 0; i < 3; i++) {
		CMStringW s(names[i]);
		s.Trim();
		if (!s.IsEmpty()) {
			w.u32(2 + i).lps1251(s);
			bAny = true;
		}
	}
	return bAny ? StartSearch(w) : nullptr;
}

int CMrimProto::GetInfo(MCONTACT hContact, int)
{
	CMStringA email(MrimText::normalize((hContact ? getMStringW(hContact, "e-mail") : getMStringW("e-mail")).c_str()));
	if (!m_bOnline || email.IsEmpty())
		return 1;

	MrimWriter w;
	writeEmailQuery(w, email);

	MrimPending p;
	p.kind = MrimPending::INFO;
	p.hContact = hContact;
	p.email = email;
	return Send(MRIM_CS_WP_REQUEST, w.data(), &p) ? 0 : 1;
}
