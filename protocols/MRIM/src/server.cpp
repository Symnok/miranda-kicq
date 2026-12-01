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

// The connection, as OpenMRIM does it:
//   connect host:port -> a redirector answers "host:port\n" at once and closes, a session
//   server says nothing -> HELLO -> HELLO_ACK (ping period) -> LOGIN2 -> LOGIN_ACK / LOGIN_REJ
//   -> USER_INFO, CONTACT_LIST2, OFFLINE_MESSAGE_ACK ... ; PING every ping period
//   (mrim-server drops a client after 20 s without one)

#include "stdafx.h"

#define REDIRECT_WAIT_MS 2500
#define TYPING_SECONDS 10

/////////////////////////////////////////////////////////////////////////////////////////
// the session thread

void CMrimProto::ServerThread(void *)
{
	m_iLoginError = 0;
	m_bHelloDone = false;
	m_iPingPeriod = 30;
	m_szLogin = MrimText::normalize(getMStringW("e-mail").c_str());
	{
		mir_cslock lck(m_csRoster);
		m_contacts.clear();
		m_groups.clear();
		m_waiting.clear();
		m_bNoServerGroups = false;
	}
	{
		mir_cslock lck(m_csPending);
		m_pending.clear();
	}

	CMStringA szServer(ServerHost());
	int port = ServerPort();
	debugLogA("connecting to %s:%d as %s", szServer.c_str(), port, m_szLogin.c_str());

	HNETLIBCONN hConn = szServer.IsEmpty() ? nullptr : ConnectToSession(szServer, port);
	if (hConn == nullptr) {
		if (!m_bTerminated)
			m_iLoginError = LOGINERR_NONETWORK;
	}
	else {
		{
			mir_cslock lck(m_csSend);
			m_hConn = hConn;
			m_seq = 1;
		}
		Send(MRIM_CS_HELLO, bytes_t());

		bytes_t inbound;
		char buf[8192];
		bool bGoOn = true;
		while (bGoOn && !m_bTerminated) {
			NETLIBSELECT nls = {};
			nls.dwTimeout = 1000;
			nls.hReadConns[0] = hConn;
			int ret = Netlib_Select(&nls);
			if (m_bTerminated || ret < 0)
				break;
			if (ret == 0) {
				CheckTimeouts();
				continue;
			}

			int n = Netlib_Recv(hConn, buf, sizeof(buf), MSG_NODUMP);
			if (n <= 0) {
				debugLogA("connection closed by server");
				break;
			}
			inbound.append(buf, n);

			while (inbound.size() >= MRIM_HEADER_SIZE) {
				MrimReader h(inbound);
				uint32_t magic = h.u32();
				h.u32(); // protocol version
				uint32_t seq = h.u32();
				uint32_t msg = h.u32();
				uint32_t dlen = h.u32();
				if (magic != MRIM_MAGIC || dlen > 4 * 1024 * 1024) {
					debugLogA("protocol error: bad packet (magic %08x, length %u)", magic, dlen);
					bGoOn = false;
					break;
				}
				if (inbound.size() < MRIM_HEADER_SIZE + dlen)
					break;

				bytes_t body(inbound.substr(MRIM_HEADER_SIZE, dlen));
				Netlib_Dump(hConn, inbound.data(), MRIM_HEADER_SIZE + dlen, false, 0);
				inbound.erase(0, MRIM_HEADER_SIZE + dlen);
				if (!Dispatch(msg, seq, body)) {
					bGoOn = false;
					break;
				}
			}
			CheckTimeouts();
		}

		{
			mir_cslock lck(m_csSend);
			m_hConn = nullptr;
		}
		Netlib_CloseHandle(hConn);
	}

	debugLogA("session finished");
	m_bOnline = false;
	FtDropPending();

	int iOldStatus = m_iStatus;
	m_iStatus = m_iDesiredStatus = ID_STATUS_OFFLINE;
	setAllContactStatuses(ID_STATUS_OFFLINE);
	for (auto &hContact : AccContacts())
		db_unset(hContact, "CList", "StatusMsg");
	if (m_iLoginError)
		ProtoBroadcastAck(0, ACKTYPE_LOGIN, ACKRESULT_FAILED, nullptr, m_iLoginError);
	ProtoBroadcastAck(0, ACKTYPE_STATUS, ACKRESULT_SUCCESS, (HANDLE)iOldStatus, m_iStatus);
}

// Opens the connection to the session server. When host:port is MRIM's redirector (port 2042
// usually), it answers "address:port\n" and closes; we then connect there. A session server
// says nothing before HELLO.
HNETLIBCONN CMrimProto::ConnectToSession(const char *host, int port)
{
	HNETLIBCONN hConn = Netlib_OpenConnection(m_hNetlibUser, host, port, 20);
	if (hConn == nullptr) {
		debugLogA("cannot connect to %s:%d", host, port);
		return nullptr;
	}

	CMStringA got;
	bool bClosed = false;
	DWORD dwStart = GetTickCount();
	while (got.GetLength() < 512 && !m_bTerminated) {
		int left = REDIRECT_WAIT_MS - int(GetTickCount() - dwStart);
		if (left <= 0)
			break;

		NETLIBSELECT nls = {};
		nls.dwTimeout = left;
		nls.hReadConns[0] = hConn;
		if (Netlib_Select(&nls) <= 0)
			break;

		char buf[256];
		int n = Netlib_Recv(hConn, buf, sizeof(buf), MSG_NODUMP);
		if (n <= 0) {
			bClosed = true;
			break;
		}
		got.Append(buf, n);
		if (got[got.GetLength() - 1] == '\n')
			break;
	}

	if (got.IsEmpty() && !bClosed) {
		debugLogA("%s:%d is a session server", host, port);
		return hConn;
	}
	Netlib_CloseHandle(hConn);

	got.Trim();
	int colon = got.ReverseFind(':');
	int toPort = colon > 0 ? atoi(got.Mid(colon + 1)) : 0;
	if (toPort <= 0 || toPort > 65535) {
		debugLogA("bad redirect from the server: %s", got.c_str());
		return nullptr;
	}
	CMStringA toHost(got.Left(colon));
	toHost.Trim();
	debugLogA("redirected to %s:%d", toHost.c_str(), toPort);
	if (m_bTerminated)
		return nullptr;

	hConn = Netlib_OpenConnection(m_hNetlibUser, toHost, toPort, 20);
	if (hConn == nullptr && mir_strcmpi(toHost, host)) {
		// a server behind NAT may name its inner address: try the port on the host we know
		debugLogA("%s unreachable, trying %s:%d", toHost.c_str(), host, toPort);
		hConn = Netlib_OpenConnection(m_hNetlibUser, host, toPort, 20);
	}
	return hConn;
}

void CMrimProto::ShutdownSession()
{
	m_bTerminated = true;

	mir_cslock lck(m_csSend);
	if (m_hConn)
		Netlib_Shutdown(m_hConn);
}

// returns the packet's seq, 0 when there is no connection
uint32_t CMrimProto::Send(int msg, const bytes_t &body, MrimPending *pending)
{
	mir_cslock lck(m_csSend);
	if (m_hConn == nullptr)
		return 0;

	uint32_t seq = m_seq++;
	if (pending) {
		mir_cslock lck2(m_csPending);
		m_pending[seq] = *pending;
	}

	MrimWriter w;
	w.u32(MRIM_MAGIC).u32(MRIM_PROTO_VERSION).u32(seq).u32(msg).u32(uint32_t(body.size()));
	for (int i = 0; i < 6; i++)
		w.u32(0); // from, fromport, reserved
	w.raw(body);

	if (msg == MRIM_CS_LOGIN2) // carries the password
		debugLogA("LOGIN2 sent");
	else
		Netlib_Dump(m_hConn, w.data().data(), w.data().size(), true, 0);
	Netlib_Send(m_hConn, w.data().data(), (int)w.data().size(), MSG_NODUMP);
	return seq;
}

void CMrimProto::CheckTimeouts()
{
	time_t now = time(0);
	if (m_bHelloDone && now - m_lastPing >= m_iPingPeriod) {
		m_lastPing = now;
		Send(MRIM_CS_PING, bytes_t());
	}
}

/////////////////////////////////////////////////////////////////////////////////////////
// statuses

static int mirandaStatus(uint32_t st, const CMStringA &uri)
{
	if ((st & MRIM_STATUS_FLAG_INVISIBLE) && (st & ~MRIM_STATUS_FLAG_INVISIBLE) != MRIM_STATUS_OFFLINE)
		return ID_STATUS_INVISIBLE;

	switch (st) {
	case MRIM_STATUS_OFFLINE:
	case MRIM_STATUS_UNDETERMINATED:
		return ID_STATUS_OFFLINE;
	case MRIM_STATUS_AWAY:
		return ID_STATUS_AWAY;
	case MRIM_STATUS_USER_DEFINED:
		if (!mir_strcmpi(uri, "status_dnd"))
			return ID_STATUS_DND;
		if (!mir_strcmpi(uri, "status_chat"))
			return ID_STATUS_FREECHAT;
		if (!mir_strcmpi(uri, "status_away"))
			return ID_STATUS_AWAY;
		return ID_STATUS_ONLINE;
	}
	return ID_STATUS_ONLINE;
}

// the text under a contact's name: its status description, or the title of an X-status
static CMStringW statusText(uint32_t st, const CMStringA &uri, const CMStringW &title, const CMStringW &desc)
{
	CMStringW res(desc);
	res.Trim();
	if (!res.IsEmpty())
		return res;

	CMStringA u(uri);
	u.MakeLower();
	if (st == MRIM_STATUS_USER_DEFINED && u.Left(7) == "status_" && u != "status_dnd" && u != "status_chat") {
		res = title;
		res.Trim();
	}
	return res;
}

// client="magent" name="..." version="..."
static CMStringA uaValue(const CMStringA &ua, const char *key)
{
	CMStringA pat(FORMAT, "%s=\"", key);
	int i = ua.Find(pat);
	if (i == -1)
		return CMStringA();
	i += pat.GetLength();
	int e = ua.Find('"', i);
	return e == -1 ? CMStringA() : ua.Mid(i, e - i);
}

static void setPresence(CMrimProto *ppro, MCONTACT hContact, int iStatus, const CMStringW &text)
{
	ppro->setWord(hContact, "Status", iStatus);
	if (text.IsEmpty() || iStatus == ID_STATUS_OFFLINE)
		db_unset(hContact, "CList", "StatusMsg");
	else
		db_set_ws(hContact, "CList", "StatusMsg", text);
	if (iStatus == ID_STATUS_OFFLINE)
		CallService(MS_PROTO_CONTACTISTYPING, hContact, PROTOTYPE_CONTACTTYPING_OFF);
}

/////////////////////////////////////////////////////////////////////////////////////////
// incoming packets

bool CMrimProto::Dispatch(int msg, uint32_t seq, const bytes_t &body)
{
	MrimReader r(body);
	switch (msg) {
	case MRIM_CS_HELLO_ACK:
		{
			int p = r.remaining() >= 4 ? (int)r.u32() : 30;
			m_iPingPeriod = (p > 0 && p <= 600) ? p : 30;
			m_bHelloDone = true;
			m_lastPing = time(0);
			SendLogin();
		}
		break;

	case MRIM_CS_LOGIN_ACK:
		{
			debugLogA("logged in (ping every %d s)", m_iPingPeriod);
			m_bOnline = true;
			int iOldStatus = m_iStatus;
			m_iStatus = m_iDesiredStatus;
			ProtoBroadcastAck(0, ACKTYPE_STATUS, ACKRESULT_SUCCESS, (HANDLE)iOldStatus, m_iStatus);
		}
		break;

	case MRIM_CS_LOGIN_REJ:
		{
			CMStringA why(r.remaining() >= 4 ? r.lpsA() : CMStringA());
			debugLogA("login refused: %s", why.c_str());
			CMStringA low(why);
			low.MakeLower();
			m_iLoginError = (why.IsEmpty() || low.Find("invalid") != -1) ? LOGINERR_WRONGPASSWORD : LOGINERR_WRONGPROTOCOL;
		}
		return false;

	case MRIM_CS_LOGOUT:
		{
			uint32_t why = r.remaining() >= 4 ? r.u32() : 0;
			debugLogA("the server logged us out (%u)", why);
			if (why & LOGOUT_NO_RELOGIN_FLAG)
				m_iLoginError = LOGINERR_OTHERLOCATION;
		}
		return false;

	case MRIM_CS_CONNECTION_PARAMS:
		if (r.remaining() >= 4) {
			int p = (int)r.u32();
			if (p > 0 && p <= 600)
				m_iPingPeriod = p;
		}
		break;

	case MRIM_CS_USER_INFO:
		OnUserInfo(r);
		break;

	case MRIM_CS_ANKETA_INFO:
		OnAnketa(seq, r);
		break;

	case MRIM_CS_CONTACT_LIST2:
		OnContactList(r);
		break;

	case MRIM_CS_USER_STATUS:
		OnUserStatus(r);
		break;

	case MRIM_CS_MESSAGE_ACK:
		OnIncomingMessage(r);
		break;

	case MRIM_CS_MESSAGE_STATUS:
		OnMessageStatus(seq, r);
		break;

	case MRIM_CS_OFFLINE_MESSAGE_ACK:
		OnOfflineMessage(r);
		break;

	case MRIM_CS_AUTHORIZE_ACK:
		{
			// the contact has authorized us
			CMStringA who(MrimText::normalize(r.lpsA().c_str()));
			if (MCONTACT hContact = FindContact(who))
				delSetting(hContact, "Auth");
		}
		break;

	case MRIM_CS_ADD_CONTACT_ACK:
	case MRIM_CS_MODIFY_CONTACT_ACK:
		OnContactAck(seq, r);
		break;

	case MRIM_CS_FILE_TRANSFER:
		OnFileOffer(r);
		break;

	case MRIM_CS_FILE_TRANSFER_ACK:
		OnFileAck(r);
		break;

	case MRIM_CS_PROXY:
		OnProxy(r);
		break;

	case MRIM_CS_PROXY_ACK:
		OnProxyAck(r);
		break;

	case MRIM_CS_CALL:
	case MRIM_CS_CALL2:
	case MRIM_CS_CALL_ACK:
		debugLogA("call packet %04x ignored: no voice calls here", msg);
		break;

	default:
		debugLogA("packet %04x (%u bytes) ignored", msg, (unsigned)body.size());
	}
	return true;
}

void CMrimProto::OnUserInfo(MrimReader &r)
{
	while (r.remaining() >= 4) {
		CMStringA key(r.lpsA());
		if (r.remaining() < 4)
			break;
		bytes_t v(r.lps());
		if (!key.CompareNoCase("MRIM.NICKNAME")) {
			CMStringW wszNick(MrimText::decodeUser(v));
			if (!wszNick.IsEmpty())
				setWString("Nick", wszNick);
		}
	}
}

void CMrimProto::OnContactList(MrimReader &r)
{
	uint32_t code = r.u32();
	if (code != GET_CONTACTS_OK) {
		debugLogA("contact list error %u", code);
		return;
	}

	uint32_t groups = r.u32();
	CMStringA gmask(r.lpsA()), cmask(r.lpsA());

	std::vector<uint32_t> gflags;
	std::vector<CMStringW> gnames;
	for (uint32_t i = 0; i < groups && r.remaining() > 0 && !r.bad(); i++) {
		uint32_t flags = 0;
		CMStringW name;
		for (int j = 0; j < gmask.GetLength(); j++) {
			if (gmask[j] == 'u') {
				uint32_t v = r.u32();
				if (j == 0)
					flags = v;
			}
			else if (gmask[j] == 's') {
				bytes_t v(r.lps());
				if (j == 1)
					name = MrimText::decodeUser(v);
			}
			else {
				debugLogA("unknown group mask %s", gmask.c_str());
				return;
			}
		}
		gflags.push_back(flags);
		gnames.push_back(name);
	}

	// kicq.su's server sends each group's number (1, 2, ...) where MRIM has its flags, and its
	// contacts point to that number; elsewhere the flags carry CONTACT_FLAG_GROUP and the index
	bool bNumbered = !gflags.empty();
	for (size_t i = 0; i < gflags.size(); i++)
		bNumbered &= gflags[i] == i + 1;

	std::vector<MrimGroup> newGroups;
	for (size_t i = 0; i < gflags.size(); i++) {
		if (bNumbered || !(gflags[i] & CONTACT_FLAG_REMOVED)) {
			MrimGroup g;
			g.index = bNumbered ? int(gflags[i]) : int(i);
			g.name = gnames[i].IsEmpty() ? CMStringW(FORMAT, L"Group %d", int(i + 1)) : gnames[i];
			newGroups.push_back(g);
		}
	}

	struct Item
	{
		CMStringA email;
		CMStringW nick, statusText;
		int group, status;
		bool bAuth;
		CMStringA mirVer;
	};
	std::vector<Item> items;
	std::map<std::string, MrimContact> newContacts;

	int id = MRIM_FIRST_CONTACT_ID;
	while (r.remaining() > 0 && !r.bad()) {
		uint32_t flags = 0, group = 0, serverFlags = 0, st = 0;
		CMStringA email, uri, ua;
		CMStringW nick, title, desc;
		for (int j = 0; j < cmask.GetLength(); j++) {
			if (cmask[j] == 'u') {
				uint32_t v = r.u32();
				switch (j) {
				case 0: flags = v; break;
				case 1: group = v; break;
				case 4: serverFlags = v; break;
				case 5: st = v; break;
				}
			}
			else if (cmask[j] == 's') {
				bytes_t v(r.lps());
				switch (j) {
				case 2: email.SetString(v.data(), (int)v.size()); email.Trim(); break;
				case 3: nick = MrimText::decodeUser(v); break;
				case 7: uri.SetString(v.data(), (int)v.size()); break;
				case 8: title = MrimText::decodeUser(v); break;
				case 9: desc = MrimText::decodeUser(v); break;
				case 11: ua.SetString(v.data(), (int)v.size()); break;
				}
			}
			else {
				debugLogA("unknown contact mask %s", cmask.c_str());
				return;
			}
		}
		if (r.bad())
			break;

		CMStringA low(email);
		low.MakeLower();
		if (!(flags & (CONTACT_FLAG_GROUP | CONTACT_FLAG_REMOVED)) && group != MRIM_PHONE_GROUP && !low.IsEmpty() && low.Left(5) != "phone") {
			nick.Trim();
			MrimContact &c = newContacts[low.c_str()];
			c.id = id;
			c.flags = flags;
			c.group = group;
			c.nick = nick.IsEmpty() ? CMStringW(_A2T(low).get()) : nick;

			Item it;
			it.email = low;
			it.nick = c.nick;
			it.group = group;
			it.status = mirandaStatus(st, uri);
			it.statusText = statusText(st, uri, title, desc);
			it.bAuth = (serverFlags & CONTACT_INTFLAG_NOT_AUTHORIZED) == 0;
			CMStringA client(uaValue(ua, "name")), version(uaValue(ua, "version"));
			if (client.IsEmpty())
				client = uaValue(ua, "client");
			if (!client.IsEmpty())
				it.mirVer = version.IsEmpty() ? client : client + " " + version;
			items.push_back(it);
		}
		id++;
	}

	std::map<int, CMStringW> groupNames;
	{
		mir_cslock lck(m_csRoster);
		m_groups = newGroups;
		m_bNoServerGroups = newGroups.empty();
		m_contacts = newContacts;
		for (auto &g : newGroups)
			groupNames[g.index] = g.name;
	}
	debugLogA("contact list: %d group(s), %d contact(s)", (int)newGroups.size(), (int)items.size());

	for (auto &it : items) {
		MCONTACT hContact = FindContact(it.email);
		bool bNew = (hContact == 0);
		if (bNew)
			hContact = CreateContact(it.email, false);

		Contact::PutOnList(hContact);
		if (bNew)
			Contact::Hide(hContact, false);

		if (it.bAuth)
			delSetting(hContact, "Auth");
		else
			setByte(hContact, "Auth", 1);

		if (getMStringW(hContact, "Nick").IsEmpty())
			setWString(hContact, "Nick", it.nick);
		// m_contacts already holds the nick, so OnSettingChanged takes this for the server's echo
		if (db_get_wsm(hContact, "CList", "MyHandle") != it.nick)
			db_set_ws(hContact, "CList", "MyHandle", it.nick);

		auto g = groupNames.find(it.group);
		if (g != groupNames.end()) {
			ptrW wszOld(Clist_GetGroup(hContact));
			if (mir_wstrcmp(wszOld, g->second)) {
				Clist_GroupCreate(0, g->second);
				Clist_SetGroup(hContact, g->second);
			}
		}

		if (!it.mirVer.IsEmpty())
			setString(hContact, "MirVer", it.mirVer);
		setPresence(this, hContact, it.status, it.statusText);
	}

	// the server knows no more of them: shown offline (a list that came again after an edit)
	for (auto &hContact : AccContacts()) {
		CMStringA email(MrimText::normalize(getMStringA(hContact, "e-mail").c_str()));
		if (newContacts.find(email.c_str()) == newContacts.end() && getWord(hContact, "Status", ID_STATUS_OFFLINE) != ID_STATUS_OFFLINE)
			setPresence(this, hContact, ID_STATUS_OFFLINE, CMStringW());
	}
}

void CMrimProto::OnUserStatus(MrimReader &r)
{
	uint32_t st = r.u32();
	CMStringA uri(r.lpsA());
	CMStringA email;
	CMStringW title, desc;
	CMStringA ua;

	bool bShort = r.remaining() == 0;
	if (bShort) {
		email = uri; // the old (pre-1.14) form, still sent by kicq.su: status and e-mail only
		uri.Empty();
	}
	else {
		title = MrimText::decodeUser(r.lps());
		desc = MrimText::decodeUser(r.lps());
		email = r.lpsA();
		if (r.remaining() >= 4) {
			r.u32(); // features
			if (r.remaining() >= 4)
				ua = r.lpsA();
		}
	}
	if (email.IsEmpty())
		return;

	MCONTACT hContact = FindContact(MrimText::normalize(email.c_str()));
	if (hContact == 0)
		return;

	setPresence(this, hContact, mirandaStatus(st, uri), statusText(st, uri, title, desc));

	CMStringA client(uaValue(ua, "name")), version(uaValue(ua, "version"));
	if (client.IsEmpty())
		client = uaValue(ua, "client");
	if (!client.IsEmpty())
		setString(hContact, "MirVer", version.IsEmpty() ? client : client + " " + version);
}

void CMrimProto::OnIncomingMessage(MrimReader &r)
{
	uint32_t msgId = r.u32();
	uint32_t flags = r.u32();
	CMStringA from(r.lpsA());
	bytes_t text(r.lps());
	if (r.bad())
		return;

	if (!(flags & MESSAGE_FLAG_NORECV) && !from.IsEmpty()) {
		MrimWriter w;
		w.lpsA(MrimText::normalize(from.c_str())).u32(msgId);
		Send(MRIM_CS_MESSAGE_RECV, w.data());
	}
	Deliver(from, flags, text, time(0), false);
}

// one message (live or offline) as its flags say: typing, authorization request, text
void CMrimProto::Deliver(const CMStringA &szFrom, uint32_t flags, const bytes_t &text, time_t when, bool bOffline)
{
	CMStringA from(MrimText::normalize(szFrom.c_str()));
	if (from.IsEmpty())
		return;

	if (flags & (MESSAGE_FLAG_SMS | MESSAGE_SMS_DELIVERY_REPORT | MESSAGE_FLAG_MULTICHAT)) {
		debugLogA("message from %s with flags %08x not shown", from.c_str(), flags);
		return;
	}

	// a call signal of OpenMRIM (also as an ordinary message from kicq.su): never shown
	if (MrimText::hasPrefix(text, MRIM_CALL_MARK)) {
		debugLogA("call signal from %s ignored", from.c_str());
		return;
	}

	MCONTACT hContact = FindContact(from);

	if (flags & MESSAGE_FLAG_NOTIFY) {
		if (hContact && !bOffline)
			CallService(MS_PROTO_CONTACTISTYPING, hContact, TYPING_SECONDS);
		return;
	}

	if (hContact == 0)
		hContact = CreateContact(from, true);
	CallService(MS_PROTO_CONTACTISTYPING, hContact, PROTOTYPE_CONTACTTYPING_OFF);

	if (flags & MESSAGE_FLAG_AUTHORIZE) {
		CMStringW reason(MrimText::authText(text, flags));

		// mrim-server passes one on with the add and OpenMRIM sends one more: shown once a minute
		static std::map<std::string, time_t> lastRequest;
		time_t now = time(0);
		auto &last = lastRequest[(CMStringA(m_szModuleName) + ":" + from).c_str()];
		if (now - last < 60)
			return;
		last = now;

		DB::AUTH_BLOB blob(hContact, T2Utf(getMStringW(hContact, "Nick")), nullptr, nullptr, from, T2Utf(reason));
		DB::EventInfo dbei;
		dbei.iTimestamp = when;
		dbei.cbBlob = blob.size();
		dbei.pBlob = blob;
		ProtoChainRecv(hContact, PSR_AUTH, 0, (LPARAM)&dbei);
		return;
	}

	CMStringW wszText(MrimText::decodeText(text, flags));
	if (flags & MESSAGE_FLAG_ALARM)
		wszText = TranslateT("Alarm!");
	else if (flags & MESSAGE_FLAG_CONTACT)
		wszText = MrimText::contactsText(wszText);
	if (wszText.IsEmpty())
		return;

	T2Utf szText(wszText);
	DB::EventInfo dbei;
	dbei.iTimestamp = when;
	dbei.pBlob = szText.get();
	ProtoChainRecvMsg(hContact, dbei);
}

void CMrimProto::OnOfflineMessage(MrimReader &r)
{
	bytes_t uidl(r.raw(8));
	bytes_t mail(r.lps());
	if (r.bad())
		return;

	MrimOfflineMessage m;
	if (m.parse(mail))
		Deliver(m.from, m.flags, m.text, m.time > 0 ? m.time : time(0), true);
	else
		debugLogA("offline message not understood, deleted anyway");

	Send(MRIM_CS_DELETE_OFFLINE_MESSAGE, uidl);
}

void CMrimProto::OnMessageStatus(uint32_t seq, MrimReader &r)
{
	uint32_t code = r.remaining() >= 4 ? r.u32() : 0xFFFFFFFF;

	MrimPending p;
	{
		mir_cslock lck(m_csPending);
		auto it = m_pending.find(seq);
		if (it == m_pending.end() || it->second.kind != MrimPending::MSG)
			return;
		p = it->second;
		m_pending.erase(it);
	}

	if (code == MESSAGE_DELIVERED)
		ProtoBroadcastAck(p.hContact, ACKTYPE_MESSAGE, ACKRESULT_SUCCESS, (HANDLE)p.msgSeq, 0);
	else {
		debugLogA("message to %s not delivered: %08x", p.email.c_str(), code);
		CMStringW wszError(FORMAT, TranslateT("The server refused the message (error %u)"), code);
		ProtoBroadcastAck(p.hContact, ACKTYPE_MESSAGE, ACKRESULT_FAILED, (HANDLE)p.msgSeq, (LPARAM)wszError.c_str());
	}
}

void CMrimProto::OnContactAck(uint32_t seq, MrimReader &r)
{
	uint32_t code = r.remaining() >= 4 ? r.u32() : CONTACT_OPER_ERROR;
	int newId = r.remaining() >= 4 ? (int)r.u32() : -1;

	MrimPending p;
	{
		mir_cslock lck(m_csPending);
		auto it = m_pending.find(seq);
		if (it == m_pending.end())
			return;
		p = it->second;
		m_pending.erase(it);
	}

	bool bOk = code == CONTACT_OPER_SUCCESS || code == CONTACT_OPER_USER_EXISTS;
	debugLogA("contact operation %d for %s: code %u, id %d", p.kind, p.kind == MrimPending::ADDGROUP ? T2Utf(p.name).get() : p.email.c_str(), code, newId);

	switch (p.kind) {
	case MrimPending::MODIFY:
		// Some servers (kicq.su's) number contacts with their database ids instead of "position
		// + 20", so a change by our id fails with ERROR. Adding the contact again (it is already
		// there) answers with its real id; the change is then sent once more with it.
		if (code == CONTACT_OPER_ERROR && !p.bRetried) {
			int group;
			CMStringW nick;
			{
				mir_cslock lck(m_csRoster);
				auto it = m_contacts.find(p.email.c_str());
				group = it != m_contacts.end() ? it->second.group : 0;
				nick = it != m_contacts.end() ? it->second.nick : CMStringW();
			}
			if (p.body.size() >= 12) {
				MrimReader b(p.body);
				b.u32(); b.u32();
				group = (int)b.u32();
			}

			MrimWriter w;
			w.u32(CONTACT_FLAG_UNICODE_NAME).u32(group);
			w.lpsA(p.email).lpsW(nick.IsEmpty() ? CMStringW(_A2T(p.email).get()) : nick);
			w.lpsA("").lpsA("").u32(0); // phones; no authorization request this time

			debugLogA("%s: change refused, learning its id by adding it again", p.email.c_str());
			MrimPending q(p);
			q.kind = MrimPending::LEARNID;
			Send(MRIM_CS_ADD_CONTACT, w.data(), &q);
		}
		break;

	case MrimPending::LEARNID:
		if (bOk && newId >= 0 && p.body.size() >= 8) {
			for (int i = 0; i < 4; i++)
				p.body[i] = char(newId >> (8 * i));
			{
				// a removed contact is not there anymore: the new id goes with the packet only
				mir_cslock lck(m_csRoster);
				auto it = m_contacts.find(p.email.c_str());
				if (it != m_contacts.end())
					it->second.id = newId;
			}
			debugLogA("%s has id %d on this server; sending the change again", p.email.c_str(), newId);
			MrimPending q(p);
			q.kind = MrimPending::MODIFY;
			q.bRetried = true;
			Send(MRIM_CS_MODIFY_CONTACT, p.body, &q);
		}
		break;

	case MrimPending::ADD:
		if (bOk) {
			if (newId >= 0) {
				mir_cslock lck(m_csRoster);
				MrimContact &c = m_contacts[p.email.c_str()];
				c.id = newId;
				c.flags = 0;
				c.nick = ContactNick(p.hContact, p.email);
				c.group = 0;
			}
			// kicq.su adds the contact but passes no request on: ask for authorization ourselves.
			// Where the server does (mrim-server), the other side gets it twice and shows it once.
			SendAuthRequest(p.email, L"");
		}
		else debugLogA("adding %s refused: %u", p.email.c_str(), code);
		break;

	case MrimPending::ADDGROUP:
		{
			std::vector<MrimWaiting> waiting;
			{
				mir_cslock lck(m_csRoster);
				auto it = m_waiting.find(p.name.c_str());
				if (it != m_waiting.end()) {
					waiting = it->second;
					m_waiting.erase(it);
				}
				if (bOk && newId >= 0)
					m_groups.push_back({ newId, p.name });
			}
			// a server that cannot make groups (kicq.su) still takes contacts with index 0
			int idx = (bOk && newId >= 0) ? newId : 0;
			for (auto &wt : waiting) {
				if (wt.bMove)
					SendModify(wt.hContact, idx, 0);
				else
					SendAddContact(wt.hContact, idx);
			}
		}
		break;
	}
}

/////////////////////////////////////////////////////////////////////////////////////////
// directory answers

void CMrimProto::OnAnketa(uint32_t seq, MrimReader &r)
{
	MrimPending p;
	{
		mir_cslock lck(m_csPending);
		auto it = m_pending.find(seq);
		if (it == m_pending.end())
			return;
		p = it->second;
		m_pending.erase(it);
	}

	uint32_t status = r.remaining() >= 4 ? r.u32() : ANKETA_DBERR;
	std::vector<std::map<std::string, CMStringW>> rows;
	if (status == ANKETA_OK && r.remaining() >= 12) {
		uint32_t fields = r.u32();
		uint32_t maxRows = r.u32();
		r.u32(); // server time
		std::vector<CMStringA> keys;
		for (uint32_t i = 0; i < fields && !r.bad(); i++)
			keys.push_back(r.lpsA());

		while (r.remaining() > 0 && !r.bad() && rows.size() < max(maxRows, 1u) + 200) {
			std::map<std::string, CMStringW> row;
			for (auto &k : keys) {
				bytes_t v(r.lps());
				bool bAnsi = !k.CompareNoCase("Username") || !k.CompareNoCase("Domain") || !k.CompareNoCase("Email");
				CMStringA key(k);
				key.MakeLower();
				row[key.c_str()] = bAnsi ? MrimText::fromCp1251(v) : MrimText::decodeUser(v);
			}
			if (r.bad())
				break;
			rows.push_back(row);
		}
	}
	debugLogA("directory answer %u: %d row(s)", status, (int)rows.size());

	auto value = [](std::map<std::string, CMStringW> &row, const char *key) {
		auto it = row.find(key);
		CMStringW v(it == row.end() ? CMStringW() : it->second);
		v.Trim();
		return v;
	};

	// some servers: Username is the whole address, no Domain
	auto emailOf = [&](std::map<std::string, CMStringW> &row) {
		CMStringW mail(value(row, "email"));
		if (mail.Find('@') > 0)
			return mail;
		CMStringW user(value(row, "username"));
		if (user.Find('@') > 0)
			return user;
		CMStringW domain(value(row, "domain"));
		return domain.IsEmpty() ? user : user + L"@" + domain;
	};

	if (p.kind == MrimPending::SEARCH) {
		for (auto &row : rows) {
			CMStringW email(emailOf(row)), nick(value(row, "nickname")), first(value(row, "firstname")), last(value(row, "lastname"));
			email.MakeLower();
			PROTOSEARCHRESULT psr = {};
			psr.cbSize = sizeof(psr);
			psr.flags = PSR_UNICODE;
			psr.id.w = email.GetBuffer();
			psr.email.w = email.GetBuffer();
			psr.nick.w = nick.GetBuffer();
			psr.firstName.w = first.GetBuffer();
			psr.lastName.w = last.GetBuffer();
			ProtoBroadcastAck(0, ACKTYPE_SEARCH, ACKRESULT_DATA, p.hSearch, (LPARAM)&psr);
		}
		ProtoBroadcastAck(0, ACKTYPE_SEARCH, ACKRESULT_SUCCESS, p.hSearch, 0);
		return;
	}

	if (p.kind != MrimPending::INFO)
		return;

	MCONTACT hContact = p.hContact;
	if (!rows.empty()) {
		auto &row = rows[0];
		auto put = [&](const char *setting, const CMStringW &v) {
			if (v.IsEmpty())
				delSetting(hContact, setting);
			else
				setWString(hContact, setting, v);
		};
		put("Nick", value(row, "nickname"));
		put("FirstName", value(row, "firstname"));
		put("LastName", value(row, "lastname"));
		put("City", value(row, "location"));

		CMStringW sex(value(row, "sex"));
		if (sex == L"1")
			setByte(hContact, "Gender", 'M');
		else if (sex == L"2")
			setByte(hContact, "Gender", 'F');
		else
			delSetting(hContact, "Gender");

		int y = 0, m = 0, d = 0;
		if (swscanf(value(row, "birthday"), L"%d-%d-%d", &y, &m, &d) == 3 && y > 1900) {
			setWord(hContact, "BirthYear", y);
			setByte(hContact, "BirthMonth", m);
			setByte(hContact, "BirthDay", d);
		}
	}
	ProtoBroadcastAck(hContact, ACKTYPE_GETINFO, ACKRESULT_SUCCESS, (HANDLE)1, 0);
}
