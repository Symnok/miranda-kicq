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

#pragma once

// port 2042 is MRIM's redirector (it answers "host:port" and closes); a session server (2041
// usually) is used directly. The connection tells the two apart, so either can be entered.
#define MRIM_DEFAULT_PORT 2042

// the known MRIM servers; the last one, with no server, stands for "any other"
struct MrimService
{
	const char *key;
	const wchar_t *name;
	const char *server;
	int port;
};

extern const MrimService g_services[];
extern const int g_serviceCount;

// a server-side group: its number on the server and its name
struct MrimGroup
{
	int index;
	CMStringW name;
};

// a contact of the server's list, as long as the connection lives
struct MrimContact
{
	int id;          // for MODIFY_CONTACT: 20 + position, or the server's own id (kicq.su)
	uint32_t flags;  // the server's contact flags (visible/invisible/ignore lists)
	int group;       // the server's group number
	CMStringW nick;
};

// what one of our packets was, so that its answer can be matched by seq
struct MrimPending
{
	enum Kind { MSG, ADD, ADDGROUP, MODIFY, LEARNID, SEARCH, INFO };

	Kind kind;
	CMStringA email;
	MCONTACT hContact = 0;
	int msgSeq = 0;       // MSG: the id Miranda knows the message by
	CMStringW name;       // ADDGROUP: the group
	bytes_t body;         // MODIFY / LEARNID: the MODIFY_CONTACT body, to send again with another id
	bool bRetried = false;
	HANDLE hSearch = nullptr;
};

// a contact waiting for its new group (ADD_CONTACT_ACK of the group)
struct MrimWaiting
{
	MCONTACT hContact;
	bool bMove;  // false: add it, true: move it there
};

// one file of a transfer
struct MrimFtItem
{
	CMStringW name;    // what the user sees
	CMStringA wire;    // the CP1251 name that goes on the wire ("MRA_FT_GET_FILE name")
	uint32_t size = 0;
	CMStringW path;    // sending: the local file
};

// an answer from the server a transfer thread waits for
struct MrimFtEvent
{
	enum Kind { MIRROR = 1, PROXY = 2, PROXYACK = 4 };

	Kind kind;
	uint32_t status = 0;
	int type = 0;
	CMStringA addrs, data;
	bytes_t sid;
};

// one file transfer, always through the server's relay ("MRIM proxy"):
//   sender FILE_TRANSFER -> receiver ACK MIRROR -> sender PROXY -> server PROXY_ACK (relay address,
//   session id) + PROXY to the receiver -> receiver PROXY_ACK -> both PROXY_HELLO(id) on the relay
//   -> HELLO_ACK -> "MRA_FT_HELLO email\0" (receiver first) -> "MRA_FT_GET_FILE name\0" -> raw bytes
struct MrimTransfer
{
	MrimTransfer();
	~MrimTransfer();

	MCONTACT hContact = 0;
	CMStringA email;
	uint32_t reqId = 0;
	bool bSending = false;
	bool bStarted = false;              // false: an incoming offer waiting for the user
	volatile bool bCancelled = false, bDenied = false;
	HNETLIBCONN hConn = nullptr;

	std::vector<MrimFtItem> items;
	uint32_t totalSize = 0;
	CMStringW wszSavePath;              // receiving

	mir_cs csEvents;
	HANDLE hEvent;
	std::vector<MrimFtEvent> events;
};

class CMrimProto : public PROTO<CMrimProto>
{
	friend class CMrimAccountDlg;

	// connection
	HNETLIBCONN m_hConn = nullptr;
	mir_cs m_csSend;
	uint32_t m_seq = 1;
	bool m_bOnline = false, m_bTerminated = false;
	int m_iPingPeriod = 30;
	bool m_bHelloDone = false;
	time_t m_lastPing = 0;
	int m_iLoginError = 0;
	CMStringA m_szLogin;

	void __cdecl ServerThread(void *);
	HNETLIBCONN ConnectToSession(const char *host, int port);
	uint32_t Send(int msg, const bytes_t &body, MrimPending *pending = nullptr);
	void ShutdownSession();
	void CheckTimeouts();

	// inbound
	bool Dispatch(int msg, uint32_t seq, const bytes_t &body);
	void SendLogin();
	void SendChangeStatus();
	void OnContactList(MrimReader &r);
	void OnUserStatus(MrimReader &r);
	void OnIncomingMessage(MrimReader &r);
	void OnOfflineMessage(MrimReader &r);
	void OnMessageStatus(uint32_t seq, MrimReader &r);
	void OnContactAck(uint32_t seq, MrimReader &r);
	void OnAnketa(uint32_t seq, MrimReader &r);
	void OnUserInfo(MrimReader &r);
	void Deliver(const CMStringA &from, uint32_t flags, const bytes_t &text, time_t when, bool bOffline);

	// roster
	mir_cs m_csRoster;
	std::map<std::string, MrimContact> m_contacts;  // lower-case e-mail ->
	std::vector<MrimGroup> m_groups;
	bool m_bNoServerGroups = false;
	std::map<std::wstring, std::vector<MrimWaiting>> m_waiting;  // group name -> contacts

	MCONTACT FindContact(const char *email);
	MCONTACT CreateContact(const char *email, bool bTemporary);
	int FindGroupIndex(const wchar_t *name); // -1: not on the server
	CMStringW ContactGroupName(MCONTACT hContact);
	CMStringW ContactNick(MCONTACT hContact, const char *email);
	void PlaceContact(MCONTACT hContact, bool bMove);
	void SendAddContact(MCONTACT hContact, int groupIndex);
	bool SendModify(MCONTACT hContact, int groupIndex, uint32_t extraFlags);
	void SendAuthRequest(const char *email, const wchar_t *reason);

	// messages, searches
	mir_cs m_csPending;
	std::map<uint32_t, MrimPending> m_pending;
	int m_msgSeq = 0;

	HANDLE StartSearch(MrimWriter &w);

	// file transfer
	mir_cs m_csTransfers;
	std::vector<MrimTransfer*> m_arTransfers;

	MrimTransfer* FtFind(const char *email, uint32_t reqId);
	bool FtExists(MrimTransfer *t);
	void FtRemove(MrimTransfer *t);
	void FtInterrupt(MrimTransfer *t);
	void FtPost(MrimTransfer *t, const MrimFtEvent &ev);
	bool FtAwait(MrimTransfer *t, int kinds, int timeoutMs, MrimFtEvent &ev);
	void FtDropPending();
	void FtCancelAll();

	bool FtConnect(MrimTransfer *t, const char *host, int port, int timeout);
	void FtDisconnect(MrimTransfer *t);
	bool FtWrite(MrimTransfer *t, const void *data, int len);
	bool FtRead(MrimTransfer *t, void *data, int len, int timeout);
	bool FtReadCString(MrimTransfer *t, CMStringA &res, int max, int timeout);
	bool FtJoinRelay(MrimTransfer *t, const CMStringA &addrs, const bytes_t &sid);
	void FtSendAck(MrimTransfer *t, int status, const char *data);

	void OnFileOffer(MrimReader &r);
	void OnFileAck(MrimReader &r);
	void OnProxy(MrimReader &r);
	void OnProxyAck(MrimReader &r);

	void __cdecl SendFileThread(void *param);
	bool FtSendFiles(MrimTransfer *t);
	void __cdecl RecvFileThread(void *param);
	bool FtRecvFiles(MrimTransfer *t);

	// status
	CMStringW GetOwnAwayText();
	void __cdecl GetAwayMsgThread(void *param);

	// events
	int __cdecl OnSettingChanged(WPARAM, LPARAM);
	int __cdecl OnGroupChange(WPARAM, LPARAM);

public:
	CMrimProto(const char *, const wchar_t *);
	~CMrimProto();

	CMOption<wchar_t*> m_wszServer;
	CMOption<int> m_iPort;
	CMOption<wchar_t*> m_wszDefaultGroup;

	/// The key of g_services this account uses: stored, or recognised by the server.
	CMStringA ServiceKey();
	/// The profile of this account, nullptr for "Other server".
	const MrimService* Service();
	/// The server: the profile's, or the stored one for "Other server".
	CMStringA ServerHost();
	int ServerPort();

	//////////////////////////////////////////////////////////////////////////////////////
	// PROTO_INTERFACE

	MCONTACT AddToList(int flags, PROTOSEARCHRESULT *psr) override;
	MCONTACT AddToListByEvent(int flags, int iContact, MEVENT hDbEvent) override;

	int      Authorize(MEVENT hDbEvent) override;
	int      AuthDeny(MEVENT hDbEvent, const wchar_t *szReason) override;
	int      AuthRecv(MCONTACT, DB::EventInfo &dbei) override;
	int      AuthRequest(MCONTACT hContact, const wchar_t *szMessage) override;

	HANDLE   FileAllow(MCONTACT hContact, HANDLE hTransfer, const wchar_t *szPath) override;
	int      FileCancel(MCONTACT hContact, HANDLE hTransfer) override;
	int      FileDeny(MCONTACT hContact, HANDLE hTransfer, const wchar_t *szReason) override;

	INT_PTR  GetCaps(int type, MCONTACT hContact = 0) override;
	int      GetInfo(MCONTACT hContact, int infoType) override;

	HANDLE   SearchBasic(const wchar_t *id) override;
	HANDLE   SearchByEmail(const wchar_t *email) override;
	HANDLE   SearchByName(const wchar_t *nick, const wchar_t *firstName, const wchar_t *lastName) override;

	HANDLE   SendFile(MCONTACT hContact, const wchar_t *szDescription, wchar_t **ppszFiles) override;

	int      SendMsg(MCONTACT hContact, MEVENT hReplyEvent, const char *msg) override;

	int      SetStatus(int iNewStatus) override;

	HANDLE   GetAwayMsg(MCONTACT hContact) override;
	int      SetAwayMsg(int iStatus, const wchar_t *msg) override;

	int      UserIsTyping(MCONTACT hContact, int type) override;

	MWindow  OnCreateAccMgrUI(MWindow) override;
	bool     OnContactDeleted(MCONTACT, uint32_t flags) override;
	void     OnModulesLoaded() override;
	void     OnShutdown() override;

	int __cdecl OnOptionsInit(WPARAM, LPARAM);
};

struct CMPlugin : public ACCPROTOPLUGIN<CMrimProto>
{
	CMPlugin();

	int Load() override;
};
