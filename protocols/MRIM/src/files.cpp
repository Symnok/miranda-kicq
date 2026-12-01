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

// MRIM file transfer as OpenMRIM does it, always through the server's relay ("MRIM proxy"):
//
// sender                         server                          receiver
// FILE_TRANSFER (files, addrs) -------------------------------> offer shown
//                                                  (accept)  <-- FILE_TRANSFER_ACK MIRROR
// PROXY (files) --------------->  makes a session id
//              <-- PROXY_ACK OK (relay address, id)   PROXY ---> (relay address, id)
//                                              PROXY_ACK OK  <--
// relay: PROXY_HELLO(id) ------>  pairs the two  <------------- relay: PROXY_HELLO(id)
//              <-- PROXY_HELLO_ACK               PROXY_HELLO_ACK -->
// then a plain byte stream:       "MRA_FT_HELLO receiver\0"   <--
//     --> "MRA_FT_HELLO sender\0"
//                                 "MRA_FT_GET_FILE name\0"    <--  (per file)
//     --> exactly size bytes of the file
//
// The addresses we offer are a dead loopback address, so a peer that tries a direct connection
// first fails at once and goes on to the relay. mrim-server converts every packet string
// CP1251 -> UTF-8 -> CP1251, so the offer must not contain byte 0x98 (undefined in CP1251):
// file names are cleaned, and the lists are padded if a length field would hold it.

#include "stdafx.h"

#define NULL_ADDRESS     "127.0.0.1:1;"
#define FT_HELLO         "MRA_FT_HELLO"
#define FT_GET_FILE      "MRA_FT_GET_FILE"

#define OFFER_WAIT_MS    (10 * 60 * 1000)
#define PROXY_WAIT_MS    (90 * 1000)
#define CONNECT_TIMEOUT  15
#define RELAY_WAIT       30    // mrim-server drops a relay half that waits more than 20 s for its other half
#define STREAM_TIMEOUT   60
#define FT_CHUNK         16384

MrimTransfer::MrimTransfer()
{
	hEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
}

MrimTransfer::~MrimTransfer()
{
	CloseHandle(hEvent);
}

/////////////////////////////////////////////////////////////////////////////////////////
// names and offer data

// A file name both ends agree on: CP1251 only (the wire name is ANSI), no ';' (the list
// separator) or path characters, and no character whose bytes would be 0x98.
static CMStringW wireName(const wchar_t *name)
{
	CMStringW n(name), res;
	n.Trim();
	for (int i = 0; i < n.GetLength(); i++) {
		wchar_t c = n[i];
		bool bOk = c >= 0x20 && !wcschr(L";/\\:*?\"<>|", c) && (c & 0xFF) != 0x98 && (c >> 8) != 0x98;
		if (bOk) {
			char buf[4];
			BOOL bDefault = FALSE;
			bOk = WideCharToMultiByte(1251, WC_NO_BEST_FIT_CHARS, &c, 1, buf, sizeof(buf), nullptr, &bDefault) == 1 && !bDefault;
		}
		res.AppendChar(bOk ? c : '_');
	}
	while (!res.IsEmpty() && res[0] == '.')
		res.Delete(0, 1);
	return res.IsEmpty() ? CMStringW(L"file") : res;
}

static bool has98(const bytes_t &b)
{
	return b.find('\x98') != bytes_t::npos;
}

// the FILE_TRANSFER body after the e-mail, id and size (the "data" LPS), padded so that it holds no 0x98
static bytes_t offerData(const CMStringW &list, const char *addresses)
{
	for (int listPad = 0; listPad < 4; listPad++) {
		CMStringW u(list);
		for (int i = 0; i < listPad; i++)
			u.AppendChar(';');

		CMStringA addr(addresses);
		for (int pad = 0; pad < 4; pad++) {
			bytes_t uni(MrimText::toUtf16(u));
			MrimWriter d;
			d.lps(MrimText::toCp1251(u));
			d.u32(uint32_t(8 + uni.size())); // the "description": u32 1 + LPS (UTF-16 file list)
			d.u32(1);
			d.lps(uni);
			d.lpsA(addr);

			MrimWriter len;
			len.u32(uint32_t(d.data().size()));
			if (!has98(d.data()) && !has98(len.data()))
				return d.data();
			addr.AppendChar(';');
		}
	}
	return bytes_t();
}

// "name;size;name;size;" -> items
static void parseList(const CMStringW &list, const CMStringA &ansiList, std::vector<MrimFtItem> &items)
{
	std::vector<CMStringW> parts;
	std::vector<CMStringA> ansi;
	for (int pos = 0; pos <= list.GetLength();) {
		int e = list.Find(';', pos);
		if (e == -1)
			e = list.GetLength();
		parts.push_back(list.Mid(pos, e - pos));
		pos = e + 1;
	}
	for (int pos = 0; pos <= ansiList.GetLength();) {
		int e = ansiList.Find(';', pos);
		if (e == -1)
			e = ansiList.GetLength();
		ansi.push_back(ansiList.Mid(pos, e - pos));
		pos = e + 1;
	}

	for (size_t i = 0; i + 1 < parts.size(); i += 2) {
		if (parts[i].IsEmpty())
			continue;
		MrimFtItem it;
		it.name = parts[i];
		it.size = (uint32_t)_wtoi64(parts[i + 1]);
		it.wire = (i < ansi.size() && !ansi[i].IsEmpty()) ? ansi[i] : CMStringA(MrimText::toCp1251(parts[i]).c_str());
		items.push_back(it);
	}
}

// a name that came from the network must not leave the folder the user has chosen
static CMStringW sanitizeFileName(const CMStringW &wszName)
{
	CMStringW res(wszName);
	int idx = max(res.ReverseFind('\\'), res.ReverseFind('/'));
	if (idx != -1)
		res.Delete(0, idx + 1);

	for (int i = 0; i < res.GetLength(); i++)
		if (res[i] < 32 || wcschr(L"<>:\"|?*", res[i]))
			res.SetAt(i, '_');

	res.TrimRight(L". ");
	res.TrimLeft();
	if (res.IsEmpty())
		return L"file";

	CMStringW wszBase(res);
	idx = wszBase.Find('.');
	if (idx != -1)
		wszBase.Truncate(idx);
	static const wchar_t *reserved[] = { L"CON", L"PRN", L"AUX", L"NUL", L"COM1", L"COM2", L"COM3", L"COM4", L"COM5", L"COM6",
		L"COM7", L"COM8", L"COM9", L"LPT1", L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9" };
	for (auto *it : reserved)
		if (!wszBase.CompareNoCase(it))
			return L"_" + res;
	return res;
}

// never overwrites: "name.ext" becomes "name (1).ext"
static CMStringW uniquePath(const CMStringW &wszDir, const CMStringW &wszName)
{
	CMStringW res(wszDir + wszName);
	int idx = wszName.ReverseFind('.');
	CMStringW wszStem(idx > 0 ? wszName.Left(idx) : wszName), wszExt(idx > 0 ? wszName.Mid(idx) : CMStringW());
	for (int i = 1; _waccess(res, 0) == 0; i++)
		res.Format(L"%s%s (%d)%s", wszDir.c_str(), wszStem.c_str(), i, wszExt.c_str());
	return res;
}

/////////////////////////////////////////////////////////////////////////////////////////
// the list of transfers

MrimTransfer* CMrimProto::FtFind(const char *email, uint32_t reqId)
{
	for (auto *t : m_arTransfers)
		if (t->reqId == reqId && !mir_strcmpi(t->email, email))
			return t;
	return nullptr;
}

bool CMrimProto::FtExists(MrimTransfer *t)
{
	return std::find(m_arTransfers.begin(), m_arTransfers.end(), t) != m_arTransfers.end();
}

void CMrimProto::FtRemove(MrimTransfer *t)
{
	{
		mir_cslock lck(m_csTransfers);
		auto it = std::find(m_arTransfers.begin(), m_arTransfers.end(), t);
		if (it != m_arTransfers.end())
			m_arTransfers.erase(it);
	}
	delete t;
}

// stops the running thread of a transfer: whatever it waits for fails at once
void CMrimProto::FtInterrupt(MrimTransfer *t)
{
	t->bCancelled = true;
	if (t->hConn)
		Netlib_Shutdown(t->hConn);
	SetEvent(t->hEvent);
}

void CMrimProto::FtPost(MrimTransfer *t, const MrimFtEvent &ev)
{
	{
		mir_cslock lck(t->csEvents);
		t->events.push_back(ev);
	}
	SetEvent(t->hEvent);
}

// the next event of one of the kinds, false on timeout or cancel
bool CMrimProto::FtAwait(MrimTransfer *t, int kinds, int timeoutMs, MrimFtEvent &ev)
{
	DWORD dwEnd = GetTickCount() + timeoutMs;
	while (!t->bCancelled && !m_bTerminated) {
		{
			mir_cslock lck(t->csEvents);
			for (auto it = t->events.begin(); it != t->events.end(); ++it) {
				if (it->kind & kinds) {
					ev = *it;
					t->events.erase(it);
					return true;
				}
			}
		}
		int left = int(dwEnd - GetTickCount());
		if (left <= 0)
			return false;
		WaitForSingleObject(t->hEvent, min(left, 1000));
	}
	return false;
}

// the session has ended: the offers nobody answered yet cannot be answered anymore, and a
// transfer that still waits for the server will never hear from it
void CMrimProto::FtDropPending()
{
	std::vector<MrimTransfer*> dropped;
	{
		mir_cslock lck(m_csTransfers);
		for (auto it = m_arTransfers.begin(); it != m_arTransfers.end();) {
			if (!(*it)->bStarted) {
				dropped.push_back(*it);
				it = m_arTransfers.erase(it);
			}
			else {
				if ((*it)->hConn == nullptr)
					FtInterrupt(*it);
				++it;
			}
		}
	}

	for (auto *t : dropped) {
		ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, ACKRESULT_FAILED, t);
		delete t;
	}
}

void CMrimProto::FtCancelAll()
{
	mir_cslock lck(m_csTransfers);
	for (auto *t : m_arTransfers)
		FtInterrupt(t);
}

void CMrimProto::FtSendAck(MrimTransfer *t, int status, const char *data)
{
	MrimWriter w;
	w.u32(status).lpsA(t->email).u32(t->reqId).lpsA(data);
	Send(MRIM_CS_FILE_TRANSFER_ACK, w.data());
}

/////////////////////////////////////////////////////////////////////////////////////////
// the relay connection

bool CMrimProto::FtConnect(MrimTransfer *t, const char *host, int port, int timeout)
{
	FtDisconnect(t);
	if (t->bCancelled)
		return false;

	debugLogA("file transfer: connecting to %s:%d", host, port);
	HNETLIBCONN hConn = Netlib_OpenConnection(m_hNetlibUser, host, port, timeout);
	if (hConn == nullptr) {
		debugLogA("file transfer: cannot connect to %s:%d", host, port);
		return false;
	}

	mir_cslock lck(m_csTransfers);
	t->hConn = hConn;
	return !t->bCancelled;
}

void CMrimProto::FtDisconnect(MrimTransfer *t)
{
	HNETLIBCONN hConn;
	{
		mir_cslock lck(m_csTransfers);
		hConn = t->hConn;
		t->hConn = nullptr;
	}
	if (hConn)
		Netlib_CloseHandle(hConn);
}

bool CMrimProto::FtWrite(MrimTransfer *t, const void *data, int len)
{
	auto *p = (const char *)data;
	while (len > 0) {
		if (t->bCancelled)
			return false;
		int n = Netlib_Send(t->hConn, p, min(len, FT_CHUNK), MSG_NODUMP);
		if (n <= 0)
			return false;
		p += n;
		len -= n;
	}
	return true;
}

bool CMrimProto::FtRead(MrimTransfer *t, void *data, int len, int timeout)
{
	auto *p = (char *)data;
	time_t last = time(0);
	while (len > 0) {
		if (t->bCancelled)
			return false;

		NETLIBSELECT nls = {};
		nls.dwTimeout = 500;
		nls.hReadConns[0] = t->hConn;
		int ret = Netlib_Select(&nls);
		if (ret < 0)
			return false;
		if (ret == 0) {
			if (time(0) - last >= timeout) {
				debugLogA("file transfer: timeout");
				return false;
			}
			continue;
		}

		int n = Netlib_Recv(t->hConn, p, len, MSG_NODUMP);
		if (n <= 0)
			return false;
		p += n;
		len -= n;
		last = time(0);
	}
	return true;
}

bool CMrimProto::FtReadCString(MrimTransfer *t, CMStringA &res, int max, int timeout)
{
	res.Empty();
	while (true) {
		char c;
		if (!FtRead(t, &c, 1, timeout))
			return false;
		if (c == 0)
			return true;
		if (res.GetLength() >= max)
			return false;
		res.AppendChar(c);
	}
}

// joins the server's relay: PROXY_HELLO with the session id, then waits for the other side (PROXY_HELLO_ACK)
bool CMrimProto::FtJoinRelay(MrimTransfer *t, const CMStringA &addrs, const bytes_t &sid)
{
	std::vector<std::pair<CMStringA, int>> targets;
	for (int pos = 0; pos < addrs.GetLength();) {
		int e = addrs.Find(';', pos);
		if (e == -1)
			e = addrs.GetLength();
		CMStringA a(addrs.Mid(pos, e - pos));
		pos = e + 1;
		a.Trim();
		int c = a.ReverseFind(':');
		if (c > 0)
			targets.push_back({ a.Left(c), atoi(a.Mid(c + 1)) });
	}
	if (!targets.empty())
		targets.push_back({ ServerHost(), targets[0].second }); // a server behind NAT names its inner address

	for (auto &hp : targets) {
		if (t->bCancelled)
			return false;
		if (!FtConnect(t, hp.first, hp.second, CONNECT_TIMEOUT))
			continue;

		MrimWriter w;
		w.u32(MRIM_MAGIC).u32(MRIM_PROTO_VERSION).u32(1).u32(MRIM_CS_PROXY_HELLO).u32(16);
		for (int i = 0; i < 6; i++)
			w.u32(0);
		w.raw(sid);
		if (!FtWrite(t, w.data().data(), (int)w.data().size()))
			continue;

		debugLogA("file transfer: relay %s:%d, waiting for the other side", hp.first.c_str(), hp.second);
		char head[MRIM_HEADER_SIZE];
		if (!FtRead(t, head, sizeof(head), RELAY_WAIT))
			continue;

		bytes_t h(head, sizeof(head));
		MrimReader r(h);
		uint32_t magic = r.u32();
		r.u32(); r.u32();
		uint32_t msg = r.u32();
		uint32_t dlen = r.u32();
		if (magic != MRIM_MAGIC || msg != MRIM_CS_PROXY_HELLO_ACK) {
			debugLogA("file transfer: the relay answered %04x", msg);
			continue;
		}
		if (dlen > 0 && dlen < 4096) {
			std::vector<char> skip(dlen);
			if (!FtRead(t, skip.data(), dlen, STREAM_TIMEOUT))
				continue;
		}
		debugLogA("file transfer: relay joined");
		return true;
	}
	FtDisconnect(t);
	return false;
}

/////////////////////////////////////////////////////////////////////////////////////////
// packets from the session

void CMrimProto::OnFileOffer(MrimReader &r)
{
	CMStringA from(MrimText::normalize(r.lpsA().c_str()));
	uint32_t id = r.u32();
	uint32_t total = r.u32();
	bytes_t data(r.lps());
	if (r.bad() || from.IsEmpty())
		return;

	MrimReader d(data);
	CMStringA ansi(d.lpsA());
	CMStringW uni;
	uint32_t descLen = d.remaining() >= 4 ? d.u32() : 0;
	if (descLen > 0 && d.remaining() >= descLen) {
		bytes_t desc(d.raw(descLen));
		MrimReader dd(desc);
		if (dd.remaining() >= 4) {
			dd.u32(); // 1
			if (dd.remaining() >= 4)
				uni = MrimText::fromUtf16(dd.lps());
		}
	}
	CMStringA addrs(d.remaining() >= 4 ? d.lpsA() : CMStringA());

	{
		mir_cslock lck(m_csTransfers);
		if (FtFind(from, id))
			return;
	}

	auto *t = new MrimTransfer();
	t->email = from;
	t->reqId = id;
	parseList(uni.IsEmpty() ? MrimText::fromCp1251(bytes_t(ansi.c_str(), ansi.GetLength())) : uni, ansi, t->items);
	if (t->items.empty()) {
		debugLogA("empty file offer from %s", from.c_str());
		FtSendAck(t, FT_ERROR, "");
		delete t;
		return;
	}

	uint64_t sum = 0;
	for (auto &it : t->items)
		sum += it.size;
	t->totalSize = sum ? uint32_t(sum) : total;

	MCONTACT hContact = FindContact(from);
	if (hContact == 0)
		hContact = CreateContact(from, true);
	t->hContact = hContact;
	{
		mir_cslock lck(m_csTransfers);
		m_arTransfers.push_back(t);
	}

	CMStringW wszName(t->items[0].name);
	if (t->items.size() > 1)
		wszName.AppendFormat(L" (+%d)", int(t->items.size() - 1));
	debugLogA("file offer from %s: %d file(s), %u bytes, id %u, addresses %s", from.c_str(), (int)t->items.size(), t->totalSize, id, addrs.c_str());

	DB::EventInfo dbei;
	dbei.iTimestamp = time(0);
	DB::FILE_BLOB blob(t, T2Utf(wszName), "");
	blob.setSize(t->totalSize);
	ProtoChainRecvFile(hContact, blob, dbei);
}

void CMrimProto::OnFileAck(MrimReader &r)
{
	uint32_t status = r.u32();
	CMStringA from(MrimText::normalize(r.lpsA().c_str()));
	uint32_t id = r.u32();
	CMStringA data(r.remaining() >= 4 ? r.lpsA() : CMStringA());

	MrimTransfer *pending = nullptr;
	{
		mir_cslock lck(m_csTransfers);
		auto *t = FtFind(from, id);
		if (t == nullptr)
			return;

		debugLogA("file transfer %u: FILE_TRANSFER_ACK %u '%s'", id, status, data.c_str());
		switch (status) {
		case FT_OK:
			return; // the contact said yes; the mirror request (or the relay) follows

		case FT_MIRROR:
			{
				MrimFtEvent ev;
				ev.kind = MrimFtEvent::MIRROR;
				ev.data = data;
				FtPost(t, ev);
			}
			return;
		}

		// declined, cancelled or failed
		t->bDenied = t->bSending && status == FT_DECLINE;
		if (t->bStarted)
			FtInterrupt(t);
		else {
			pending = t;
			m_arTransfers.erase(std::find(m_arTransfers.begin(), m_arTransfers.end(), t));
		}
	}
	if (pending) {
		ProtoBroadcastAck(pending->hContact, ACKTYPE_FILE, ACKRESULT_FAILED, pending);
		delete pending;
	}
}

// the receiver's side: the server tells us where the relay is (the sender asked for it)
void CMrimProto::OnProxy(MrimReader &r)
{
	MrimFtEvent ev;
	ev.kind = MrimFtEvent::PROXY;
	CMStringA from(MrimText::normalize(r.lpsA().c_str()));
	uint32_t id = r.u32();
	ev.type = (int)r.u32();
	ev.data = r.lpsA();
	ev.addrs = r.lpsA();
	ev.sid = r.raw(16);
	if (r.bad())
		return;

	mir_cslock lck(m_csTransfers);
	auto *t = FtFind(from, id);
	if (ev.type != PROXY_TYPE_FILES || t == nullptr || t->bSending) {
		debugLogA("relay offer from %s id %u type %d not for us", from.c_str(), id, ev.type);
		return;
	}
	FtPost(t, ev);
}

// the sender's side: the answer to our relay request
void CMrimProto::OnProxyAck(MrimReader &r)
{
	MrimFtEvent ev;
	ev.kind = MrimFtEvent::PROXYACK;
	ev.status = r.u32();
	CMStringA to(MrimText::normalize(r.lpsA().c_str()));
	uint32_t id = r.u32();
	ev.type = (int)r.u32();
	ev.data = r.lpsA();
	ev.addrs = r.lpsA();
	ev.sid = r.raw(16);
	if (r.bad())
		return;

	mir_cslock lck(m_csTransfers);
	auto *t = FtFind(to, id);
	if (ev.type == PROXY_TYPE_FILES && t != nullptr && t->bSending)
		FtPost(t, ev);
}

/////////////////////////////////////////////////////////////////////////////////////////
// sending

HANDLE CMrimProto::SendFile(MCONTACT hContact, const wchar_t *, wchar_t **ppszFiles)
{
	CMStringA email(MrimText::normalize(getMStringA(hContact, "e-mail").c_str()));
	if (!m_bOnline || email.IsEmpty() || ppszFiles == nullptr)
		return nullptr;

	auto *t = new MrimTransfer();
	uint64_t total = 0;
	for (int i = 0; ppszFiles[i]; i++) {
		struct _stat64 st;
		if (_wstat64(ppszFiles[i], &st) || (st.st_mode & _S_IFDIR))
			continue;

		const wchar_t *p = wcsrchr(ppszFiles[i], '\\');
		MrimFtItem it;
		it.path = ppszFiles[i];
		it.name = wireName(p ? p + 1 : ppszFiles[i]);
		bytes_t wire(MrimText::toCp1251(it.name));
		it.wire.SetString(wire.data(), (int)wire.size());
		it.size = uint32_t(st.st_size);
		total += st.st_size;
		t->items.push_back(it);
	}

	// MRIM has 32 bit sizes
	if (t->items.empty() || total > 0xFFFFFFFFull) {
		delete t;
		return nullptr;
	}

	uint32_t reqId = 0;
	while (reqId == 0 || reqId > 0x7FFFFFFF)
		Utils_GetRandom(&reqId, sizeof(reqId));

	t->hContact = hContact;
	t->email = email;
	t->reqId = reqId;
	t->totalSize = uint32_t(total);
	t->bSending = t->bStarted = true;
	{
		mir_cslock lck(m_csTransfers);
		m_arTransfers.push_back(t);
	}
	ForkThread(&CMrimProto::SendFileThread, t);
	return t;
}

void CMrimProto::SendFileThread(void *param)
{
	auto *t = (MrimTransfer *)param;

	bool bOk = FtSendFiles(t);
	FtDisconnect(t);
	if (!bOk && !t->bDenied && m_bOnline)
		FtSendAck(t, FT_DECLINE, "");

	debugLogA("file transfer to %s: %s", t->email.c_str(), bOk ? "success" : "failed");
	ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, bOk ? ACKRESULT_SUCCESS : (t->bDenied ? ACKRESULT_DENIED : ACKRESULT_FAILED), t);
	FtRemove(t);
}

bool CMrimProto::FtSendFiles(MrimTransfer *t)
{
	CMStringW list;
	for (auto &it : t->items)
		list.AppendFormat(L"%s;%u;", it.name.c_str(), it.size);

	bytes_t data(offerData(list, NULL_ADDRESS));
	if (data.empty())
		return false;

	MrimWriter w;
	w.lpsA(t->email).u32(t->reqId).u32(t->totalSize).lps(data);
	if (!Send(MRIM_CS_FILE_TRANSFER, w.data()))
		return false;
	ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, ACKRESULT_SENTREQUEST, t);

	MrimFtEvent ev;
	if (!FtAwait(t, MrimFtEvent::MIRROR, OFFER_WAIT_MS, ev)) {
		debugLogA("file transfer: the contact did not answer");
		return false;
	}

	ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, ACKRESULT_CONNECTPROXY, t);
	MrimWriter px;
	px.lpsA(t->email).u32(t->reqId).u32(PROXY_TYPE_FILES);
	px.lps(MrimText::toCp1251(list)).lpsA("");
	px.raw(bytes_t(16, 0));
	px.lpsW(list); // mrim-server reads a UTF-16 file list after the session id
	if (!Send(MRIM_CS_PROXY, px.data()))
		return false;

	if (!FtAwait(t, MrimFtEvent::PROXYACK, PROXY_WAIT_MS, ev) || ev.status != PROXY_OK) {
		debugLogA("file transfer: the server's relay did not answer or refused (%u)", ev.status);
		return false;
	}

	if (!FtJoinRelay(t, ev.addrs, ev.sid))
		return false;

	CMStringA hello;
	if (!FtReadCString(t, hello, 256, STREAM_TIMEOUT) || hello.CompareNoCase(FT_HELLO " " + t->email)) {
		debugLogA("file transfer: unexpected greeting '%s'", hello.c_str());
		return false;
	}
	CMStringA ours(FT_HELLO " " + m_szLogin);
	if (!FtWrite(t, ours.c_str(), ours.GetLength() + 1))
		return false;

	ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, ACKRESULT_CONNECTED, t);

	PROTOFILETRANSFERSTATUS fts = {};
	fts.hContact = t->hContact;
	fts.flags = PFTS_UNICODE | PFTS_SENDING;
	fts.totalFiles = (int)t->items.size();
	fts.totalBytes = t->totalSize;

	std::vector<uint8_t> buf(FT_CHUNK);
	for (size_t sent = 0; sent < t->items.size(); sent++) {
		CMStringA req;
		if (!FtReadCString(t, req, 1024, STREAM_TIMEOUT))
			return false;
		if (req.Left(int(strlen(FT_GET_FILE)) + 1).CompareNoCase(FT_GET_FILE " ")) {
			debugLogA("file transfer: unexpected request '%s'", req.c_str());
			return false;
		}
		CMStringA want(req.Mid(int(strlen(FT_GET_FILE)) + 1));

		int idx = -1;
		for (size_t i = 0; i < t->items.size(); i++)
			if (!t->items[i].wire.CompareNoCase(want))
				idx = int(i);
		if (idx < 0) {
			debugLogA("file transfer: the contact asked for a file we did not offer: %s", want.c_str());
			return false;
		}

		MrimFtItem &f = t->items[idx];
		FILE *in = _wfopen(f.path, L"rb");
		if (in == nullptr) {
			debugLogW(L"file transfer: cannot open %s", f.path.c_str());
			return false;
		}

		fts.currentFileNumber = idx;
		fts.szCurrentFile.w = f.path.GetBuffer();
		fts.currentFileSize = f.size;
		fts.currentFileProgress = 0;
		ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, ACKRESULT_NEXTFILE, t);
		ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, ACKRESULT_DATA, t, (LPARAM)&fts);

		bool bOk = true;
		DWORD dwLast = GetTickCount();
		uint32_t done = 0;
		while (done < f.size) {
			size_t n = fread(buf.data(), 1, min(buf.size(), size_t(f.size - done)), in);
			if (n == 0 || !FtWrite(t, buf.data(), (int)n)) {
				bOk = false;
				break;
			}
			done += (uint32_t)n;
			fts.totalProgress += n;
			fts.currentFileProgress = done;
			if (done == f.size || GetTickCount() - dwLast >= 250) {
				dwLast = GetTickCount();
				ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, ACKRESULT_DATA, t, (LPARAM)&fts);
			}
		}
		fclose(in);
		if (!bOk)
			return false;
	}

	// the receiver closes the relay when it has everything
	char c;
	FtRead(t, &c, 1, 5);
	return true;
}

/////////////////////////////////////////////////////////////////////////////////////////
// receiving

HANDLE CMrimProto::FileAllow(MCONTACT, HANDLE hTransfer, const wchar_t *szPath)
{
	auto *t = (MrimTransfer *)hTransfer;
	{
		mir_cslock lck(m_csTransfers);
		if (!FtExists(t) || t->bStarted)
			return nullptr;
		t->bStarted = true;
		t->wszSavePath = szPath;
	}

	ForkThread(&CMrimProto::RecvFileThread, t);
	return hTransfer;
}

int CMrimProto::FileDeny(MCONTACT hContact, HANDLE hTransfer, const wchar_t *)
{
	return FileCancel(hContact, hTransfer);
}

int CMrimProto::FileCancel(MCONTACT, HANDLE hTransfer)
{
	auto *t = (MrimTransfer *)hTransfer;
	bool bStreaming;
	MrimTransfer tmp;
	{
		mir_cslock lck(m_csTransfers);
		if (!FtExists(t))
			return 1;

		tmp.email = t->email;
		tmp.reqId = t->reqId;
		bStreaming = t->hConn != nullptr;
		if (t->bStarted)
			FtInterrupt(t);
		else {
			m_arTransfers.erase(std::find(m_arTransfers.begin(), m_arTransfers.end(), t));
			delete t;
		}
	}

	if (!bStreaming && m_bOnline)
		FtSendAck(&tmp, FT_DECLINE, "");
	return 0;
}

void CMrimProto::RecvFileThread(void *param)
{
	auto *t = (MrimTransfer *)param;

	bool bOk = FtRecvFiles(t);
	FtDisconnect(t);
	if (!bOk && !t->bCancelled && m_bOnline)
		FtSendAck(t, FT_DECLINE, "");

	debugLogA("file transfer from %s: %s", t->email.c_str(), bOk ? "success" : "failed");
	ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, bOk ? ACKRESULT_SUCCESS : ACKRESULT_FAILED, t);
	FtRemove(t);
}

bool CMrimProto::FtRecvFiles(MrimTransfer *t)
{
	ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, ACKRESULT_CONNECTPROXY, t);
	FtSendAck(t, FT_MIRROR, NULL_ADDRESS);

	MrimFtEvent ev;
	if (!FtAwait(t, MrimFtEvent::PROXY, PROXY_WAIT_MS, ev)) {
		debugLogA("file transfer: the sender did not open the server's relay");
		return false;
	}

	MrimWriter w;
	w.u32(PROXY_OK).lpsA(t->email).u32(t->reqId).u32(ev.type).lpsA(ev.data).lpsA(ev.addrs).raw(ev.sid);
	Send(MRIM_CS_PROXY_ACK, w.data());

	if (!FtJoinRelay(t, ev.addrs, ev.sid))
		return false;

	CMStringA ours(FT_HELLO " " + m_szLogin);
	if (!FtWrite(t, ours.c_str(), ours.GetLength() + 1))
		return false;

	CMStringA hello;
	if (!FtReadCString(t, hello, 256, STREAM_TIMEOUT) || hello.CompareNoCase(FT_HELLO " " + t->email)) {
		debugLogA("file transfer: unexpected greeting '%s'", hello.c_str());
		return false;
	}

	ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, ACKRESULT_CONNECTED, t);

	CMStringW wszDir(t->wszSavePath);
	if (!wszDir.IsEmpty() && wszDir[wszDir.GetLength() - 1] != '\\')
		wszDir.AppendChar('\\');
	CreateDirectoryTreeW(wszDir);

	PROTOFILETRANSFERSTATUS fts = {};
	fts.hContact = t->hContact;
	fts.flags = PFTS_UNICODE;
	fts.totalFiles = (int)t->items.size();
	fts.totalBytes = t->totalSize;
	fts.szWorkingDir.w = wszDir.GetBuffer();

	std::vector<uint8_t> buf(FT_CHUNK);
	for (size_t idx = 0; idx < t->items.size(); idx++) {
		MrimFtItem &it = t->items[idx];
		CMStringA req(FT_GET_FILE " " + it.wire);
		if (!FtWrite(t, req.c_str(), req.GetLength() + 1))
			return false;

		CMStringW wszPath(uniquePath(wszDir, sanitizeFileName(it.name)));
		FILE *out = _wfopen(wszPath, L"wb");
		if (out == nullptr) {
			debugLogW(L"file transfer: cannot create %s", wszPath.c_str());
			return false;
		}

		fts.currentFileNumber = (int)idx;
		fts.szCurrentFile.w = wszPath.GetBuffer();
		fts.currentFileSize = it.size;
		fts.currentFileProgress = 0;
		ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, ACKRESULT_NEXTFILE, t);
		ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, ACKRESULT_DATA, t, (LPARAM)&fts);

		bool bOk = true;
		DWORD dwLast = GetTickCount();
		uint32_t received = 0;
		while (received < it.size) {
			int n = (int)min(buf.size(), size_t(it.size - received));
			if (!FtRead(t, buf.data(), n, STREAM_TIMEOUT) || fwrite(buf.data(), 1, n, out) != (size_t)n) {
				bOk = false;
				break;
			}
			received += n;
			fts.totalProgress += n;
			fts.currentFileProgress = received;
			if (received == it.size || GetTickCount() - dwLast >= 250) {
				dwLast = GetTickCount();
				ProtoBroadcastAck(t->hContact, ACKTYPE_FILE, ACKRESULT_DATA, t, (LPARAM)&fts);
			}
		}
		fclose(out);
		if (!bOk) {
			_wremove(wszPath);
			return false;
		}
	}
	return true;
}
