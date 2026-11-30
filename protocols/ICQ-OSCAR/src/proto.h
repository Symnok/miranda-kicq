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

#define ICQ_DEFAULT_SERVER "195.66.114.37"
#define ICQ_DEFAULT_PORT 5190
#define ICQ_DEFAULT_FILE_PROXY_PORT 5191

// the known OSCAR services; the last one, with no server, stands for "any other"
struct IcqService
{
	const char *key;
	const wchar_t *name;
	const char *server;
	int port;
	const char *fileProxy;   // "" when the service has none: files can be received, not sent
	int fileProxyPort;
	bool md5;                // MD5 login (17/06); false: the old XOR login, which uses 8 characters
};

extern const IcqService g_services[];
extern const int g_serviceCount;

// what the session knows about a server-side group
struct IcqGroup
{
	int id;
	CMStringW name;
	bool bNotInList; // the "not in list" pseudo-group (TLV 0x6A): temporary contacts
};

// per-contact state that lives only as long as the connection
struct IcqUser
{
	IcqUser(uint32_t _uin, MCONTACT _hContact) :
		uin(_uin), hContact(_hContact)
	{}

	uint32_t uin;
	MCONTACT hContact;
	int groupId = 0, ssiId = 0; // 0: not on the server-side list
	bool bAuthorized = true;
	bool bUtf8 = false, bServerRelay = false;
	bool bOnline = false;
};

struct IcqPendingMsg
{
	uint32_t uin;
	int seq;
};

struct IcqInfoRequest
{
	MCONTACT hContact;  // 0 for a search
	HANDLE hSearch;
	uint32_t uin;
	time_t started;
	CMStringW nick, firstName, lastName, email;
};

// one file transfer, from the offer to the end; a thread owns it once bStarted is set
struct IcqTransfer
{
	MCONTACT hContact = 0;
	uint32_t uin = 0;
	bytes_t cookie;
	bool bSending = false;
	bool bStarted = false;              // false: an incoming offer waiting for the user
	volatile bool bCancelled = false, bDenied = false;
	volatile bool bRedirect = false;    // the peer has named another place to meet
	HNETLIBCONN hConn = nullptr;
	uint32_t reqId = 0;                 // of our offer

	CMStringW wszName, wszDescr;
	uint32_t totalSize = 0;
	int fileCount = 0;
	std::vector<CMStringW> files;       // sending: full paths
	CMStringW wszSavePath;              // receiving

	// where the peer waits for us
	bool bPeerProxy = false;
	uint32_t ip = 0;
	int port = 0;
};

class CIcqProto : public PROTO<CIcqProto>
{
	friend class CIcqAccountDlg;

	// connection
	HNETLIBCONN m_hConn = nullptr;
	mir_cs m_csSend;
	int m_seq = 1;
	bool m_bOnline = false, m_bTerminated = false;
	bool m_bFamiliesSent = false;  // 01/17 went out on this connection
	bool m_bProbeAnswered = true;
	time_t m_lastProbe = 0;
	bytes_t m_cookie;
	CMStringA m_szUin, m_szBosHost;
	int m_iBosPort = 0;
	int m_iLoginError = 0;

	void __cdecl ServerThread(void *);
	bool RunConnection(const char *host, int port, bool bLogin);
	void Send(int channel, const bytes_t &payload);
	void Send(const OscarSnac &snac);
	void ShutdownSession();

	// inbound
	enum ConnResult { CONN_CONTINUE, CONN_REDIRECT, CONN_CLOSE };
	ConnResult HandleFlap(int channel, const bytes_t &data, bool bLogin);
	ConnResult HandleChannel4(const bytes_t &data);
	ConnResult HandleLoginSnac(const bytes_t &data);
	void HandleSnac(const bytes_t &data);
	void HandleRates(const bytes_t &data);
	void HandleRoster(const bytes_t &data, int flags);
	void FinishLogin();
	void HandleUserOnline(const bytes_t &data);
	void HandleUserOffline(const bytes_t &data);
	void HandleIncomingMessage(const bytes_t &data);
	void HandleOfflineMessage(const bytes_t &data);
	void HandleUserInfo(const bytes_t &data, uint32_t reqId);
	void HandleFileRendezvous(uint32_t uin, int msgType, const bytes_t &cookie, OscarReader &r);
	void HandleMessageAck(const bytes_t &data);
	void HandleMessageError(const bytes_t &data, uint32_t reqId);
	void HandleTyping(const bytes_t &data);
	void HandleAuthRequest(const bytes_t &data);
	void HandleAuthReply(const bytes_t &data);
	void HandleYouWereAdded(const bytes_t &data);
	void HandleSsiItem(const bytes_t &data, bool bDeleted);
	void HandleSsiResult(const bytes_t &data, uint32_t reqId);
	void DeliverMessage(uint32_t uin, const CMStringW &text, time_t when);
	void CheckTimeouts();

	// roster
	mir_cs m_csRoster;
	OBJLIST<IcqUser> m_arUsers;
	OBJLIST<IcqGroup> m_arGroups;
	std::set<CMStringW> m_offlineSeen;

	IcqUser* FindUser(uint32_t uin);
	IcqUser* AddUser(uint32_t uin, MCONTACT hContact);
	IcqGroup* FindGroup(int id);
	IcqGroup* FindGroup(const wchar_t *name);
	int NewSsiId();
	MCONTACT FindContact(uint32_t uin);
	MCONTACT CreateContact(uint32_t uin, bool bTemporary);
	void ApplyRosterItem(uint32_t uin, int groupId, int ssiId, const OscarTlvList &tlvs, bool bFromLogin);
	int ResolveGroupFor(MCONTACT hContact);

	// one SSI edit at a time, like Jasmine: the result names only the request type
	struct PendingSsi
	{
		uint32_t uin = 0;
		CMStringW name;
		int groupId = 0, ssiId = 0;
		MCONTACT hContact = 0;
	};
	PendingSsi m_pendAdd, m_pendDel, m_pendRename, m_pendGroup, m_pendGroupUpdate;
	CMStringW m_wszAddAfterGroup;   // a contact add queued until its group exists
	MCONTACT m_hAddAfterGroup = 0;

	void SsiAddContact(MCONTACT hContact, int groupId);

	// messages, info
	mir_cs m_csPending;
	std::map<uint32_t, IcqPendingMsg> m_pendingMsgs;
	std::map<uint32_t, IcqInfoRequest> m_infoRequests;
	uint32_t m_nextMsgReq = 0x1000, m_nextInfoReq = 0x2000;
	int m_msgSeq = 0;

	uint32_t RequestUserInfo(uint32_t uin, MCONTACT hContact, HANDLE hSearch);

	// file transfer
	mir_cs m_csTransfers;
	std::vector<IcqTransfer*> m_arTransfers;

	IcqTransfer* FtFind(const bytes_t &cookie);
	bool FtExists(IcqTransfer *t);
	void FtRemove(IcqTransfer *t);
	void FtInterrupt(IcqTransfer *t);
	void FtDropPending();
	void FtCancelAll();
	bool FtOfferRefused(uint32_t reqId, int code);

	bool FtConnect(IcqTransfer *t, const char *host, int port, int timeout);
	void FtDisconnect(IcqTransfer *t);
	bool FtWrite(IcqTransfer *t, const void *data, int len);
	bool FtRead(IcqTransfer *t, void *data, int len, int timeout);
	bool FtProxySend(IcqTransfer *t, const bytes_t &packet);
	int  FtProxyRead(IcqTransfer *t, bytes_t &body, int timeout);
	bool FtAllocate(IcqTransfer *t, uint32_t &ip, int &port);
	bool FtJoin(IcqTransfer *t);
	bool FtReadOft(IcqTransfer *t, bytes_t &hdr, int wanted);

	void __cdecl SendFileThread(void *param);
	bool FtSendFiles(IcqTransfer *t);
	bool FtSendOne(IcqTransfer *t, int idx, PROTOFILETRANSFERSTATUS &fts);
	void __cdecl RecvFileThread(void *param);
	bool FtRecvFiles(IcqTransfer *t);
	bool FtRecvOne(IcqTransfer *t, int idx, const CMStringW &wszDir, bytes_t &hdr, PROTOFILETRANSFERSTATUS &fts);

	// status
	int MirandaToIcqStatus(int iStatus);
	int IcqToMirandaStatus(int iIcqStatus);
	void SendStatus();
	CMStringW GetOwnAwayText();
	void __cdecl GetAwayMsgThread(void *param);

	// events
	int __cdecl OnSettingChanged(WPARAM, LPARAM);
	int __cdecl OnGroupChange(WPARAM, LPARAM);

public:
	CIcqProto(const char *, const wchar_t *);
	~CIcqProto();

	CMOption<wchar_t*> m_wszServer;
	CMOption<int> m_iPort;
	CMOption<wchar_t*> m_wszDefaultGroup;
	CMOption<wchar_t*> m_wszFileProxy;
	CMOption<int> m_iFileProxyPort;
	CMOption<bool> m_bMd5Login;       // "Other server" only; a profile decides for itself

	/// The key of g_services this account uses: stored, or recognised by the server.
	CMStringA ServiceKey();
	/// kicq.ru, whose offline store mangles text unless it is written the way SendMsg does.
	bool IsKicqRu();
	/// The ARS proxy for files; empty when there is none.
	CMStringA FileProxyHost();
	int FileProxyPort();
	/// The login server: the profile's, or the stored one for "Other server".
	CMStringA ServerHost();
	int ServerPort();
	/// The profile of this account, nullptr for "Other server".
	const IcqService* Service();
	bool UseMd5Login();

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

struct CMPlugin : public ACCPROTOPLUGIN<CIcqProto>
{
	CMPlugin();

	int Load() override;
};
