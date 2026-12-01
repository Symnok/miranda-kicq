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

// MRIM (Mail.Ru Agent) protocol 1.21, ported from OpenMRIM's MrimSession / MrimFiles.
// Every packet is a 44 byte header (magic, version, seq, msg, dlen, from, fromport, 16 reserved)
// and a body. All numbers are little-endian; strings are LPS (u32 length + bytes): e-mails and
// other technical strings in CP1251, user data (nicks, group names, status titles, messages) in UTF-16LE.

#pragma once

typedef std::string bytes_t;

#define MRIM_MAGIC         0xDEADBEEF
#define MRIM_PROTO_VERSION ((1 << 16) | 21)
#define MRIM_HEADER_SIZE   44

enum
{
	MRIM_CS_HELLO = 0x1001,
	MRIM_CS_HELLO_ACK = 0x1002,
	MRIM_CS_LOGIN_ACK = 0x1004,
	MRIM_CS_LOGIN_REJ = 0x1005,
	MRIM_CS_PING = 0x1006,
	MRIM_CS_MESSAGE = 0x1008,
	MRIM_CS_MESSAGE_ACK = 0x1009,
	MRIM_CS_USER_STATUS = 0x100F,
	MRIM_CS_MESSAGE_RECV = 0x1011,
	MRIM_CS_MESSAGE_STATUS = 0x1012,
	MRIM_CS_LOGOUT = 0x1013,
	MRIM_CS_CONNECTION_PARAMS = 0x1014,
	MRIM_CS_USER_INFO = 0x1015,
	MRIM_CS_ADD_CONTACT = 0x1019,
	MRIM_CS_ADD_CONTACT_ACK = 0x101A,
	MRIM_CS_MODIFY_CONTACT = 0x101B,
	MRIM_CS_MODIFY_CONTACT_ACK = 0x101C,
	MRIM_CS_OFFLINE_MESSAGE_ACK = 0x101D,
	MRIM_CS_DELETE_OFFLINE_MESSAGE = 0x101E,
	MRIM_CS_AUTHORIZE = 0x1020,
	MRIM_CS_AUTHORIZE_ACK = 0x1021,
	MRIM_CS_CHANGE_STATUS = 0x1022,
	MRIM_CS_FILE_TRANSFER = 0x1026,
	MRIM_CS_FILE_TRANSFER_ACK = 0x1027,
	MRIM_CS_ANKETA_INFO = 0x1028,
	MRIM_CS_WP_REQUEST = 0x1029,
	MRIM_CS_CALL = 0x1031,
	MRIM_CS_CALL_ACK = 0x1032,
	MRIM_CS_CONTACT_LIST2 = 0x1037,
	MRIM_CS_LOGIN2 = 0x1038,
	MRIM_CS_PROXY = 0x1044,
	MRIM_CS_PROXY_ACK = 0x1045,
	MRIM_CS_PROXY_HELLO = 0x1046,
	MRIM_CS_PROXY_HELLO_ACK = 0x1047,
	MRIM_CS_CALL2 = 0x1049,
};

#define MESSAGE_FLAG_OFFLINE         0x00000001
#define MESSAGE_FLAG_NORECV          0x00000004
#define MESSAGE_FLAG_AUTHORIZE       0x00000008
#define MESSAGE_FLAG_SYSTEM          0x00000040
#define MESSAGE_FLAG_RTF             0x00000080
#define MESSAGE_FLAG_CONTACT         0x00000200
#define MESSAGE_FLAG_NOTIFY          0x00000400
#define MESSAGE_FLAG_SMS             0x00000800
#define MESSAGE_FLAG_MULTICAST       0x00001000
#define MESSAGE_SMS_DELIVERY_REPORT  0x00002000
#define MESSAGE_FLAG_ALARM           0x00004000
#define MESSAGE_FLAG_FLASH           0x00008000
#define MESSAGE_FLAG_v1p16           0x00100000
#define MESSAGE_FLAG_CP1251          0x00200000
#define MESSAGE_FLAG_MULTICHAT       0x00400000

#define MESSAGE_DELIVERED            0

#define MRIM_STATUS_OFFLINE          0x00000000
#define MRIM_STATUS_ONLINE           0x00000001
#define MRIM_STATUS_AWAY             0x00000002
#define MRIM_STATUS_UNDETERMINATED   0x00000003
#define MRIM_STATUS_USER_DEFINED     0x00000004
#define MRIM_STATUS_FLAG_INVISIBLE   0x80000000

#define CONTACT_FLAG_REMOVED         0x00000001
#define CONTACT_FLAG_GROUP           0x00000002
#define CONTACT_FLAG_INVISIBLE       0x00000004
#define CONTACT_FLAG_VISIBLE         0x00000008
#define CONTACT_FLAG_IGNORE          0x00000010
#define CONTACT_FLAG_UNICODE_NAME    0x00000200
#define CONTACT_INTFLAG_NOT_AUTHORIZED 0x0001

#define CONTACT_OPER_SUCCESS         0
#define CONTACT_OPER_ERROR           1
#define CONTACT_OPER_USER_EXISTS     5

#define GET_CONTACTS_OK              0
#define LOGOUT_NO_RELOGIN_FLAG       0x0010

// smileys and file transfer (through the server's relay)
#define MRIM_FEATURES                (0x00000002 | 0x00000040)

// the n-th contact of the contact list has the id 20 + n (as Miranda's MRA counted them)
#define MRIM_FIRST_CONTACT_ID        20
// phone contacts live in group 103; they are left out
#define MRIM_PHONE_GROUP             103

enum { ANKETA_NOUSER = 0, ANKETA_OK = 1, ANKETA_DBERR = 2, ANKETA_RATELIMIT = 3 };

enum { FT_DECLINE = 0, FT_OK = 1, FT_ERROR = 2, FT_INCOMPATIBLE = 3, FT_MIRROR = 4 };
enum { PROXY_DECLINE = 0, PROXY_OK = 1 };
#define PROXY_TYPE_FILES             2

// a call signal of OpenMRIM, carried in a typing notification: never shown
#define MRIM_CALL_MARK               "OpenMRIM-call:"

/////////////////////////////////////////////////////////////////////////////////////////
// little-endian buffers

class MrimWriter
{
	bytes_t m_d;

public:
	MrimWriter& u32(uint32_t v)
	{
		for (int i = 0; i < 4; i++)
			m_d.push_back(char(v >> (8 * i)));
		return *this;
	}
	MrimWriter& raw(const bytes_t &b) { m_d.append(b); return *this; }
	MrimWriter& raw(const void *p, size_t len) { m_d.append((const char *)p, len); return *this; }
	MrimWriter& lps(const bytes_t &b) { u32(uint32_t(b.size())); m_d.append(b); return *this; }
	MrimWriter& lpsA(const char *s) { return lps(bytes_t(s ? s : "")); }
	// user text: UTF-16LE
	MrimWriter& lpsW(const wchar_t *s);
	// technical text from the user (search names): CP1251
	MrimWriter& lps1251(const wchar_t *s);

	const bytes_t& data() const { return m_d; }
};

class MrimReader
{
	const bytes_t &m_d;
	size_t m_p;
	bool m_bBad = false;

public:
	MrimReader(const bytes_t &d, size_t start = 0) : m_d(d), m_p(start) {}

	size_t remaining() const { return m_p <= m_d.size() ? m_d.size() - m_p : 0; }
	bool bad() const { return m_bBad; }

	uint32_t u32();
	bytes_t raw(size_t n);
	bytes_t lps() { return raw(u32()); }
	CMStringA lpsA();   // CP1251 bytes as they are (e-mails, URIs)
};

/////////////////////////////////////////////////////////////////////////////////////////
// text

namespace MrimText
{
	CMStringW fromCp1251(const bytes_t &b);
	bytes_t toCp1251(const wchar_t *s);
	CMStringW fromUtf16(const bytes_t &b);
	bytes_t toUtf16(const wchar_t *s);

	// a user-data string: UTF-16LE when it looks like it, else CP1251 (older clients and servers)
	CMStringW decodeUser(const bytes_t &b);
	// message text: UTF-16LE (protocol 1.16+) unless flagged CP1251; without a flag it is told by its bytes
	CMStringW decodeText(const bytes_t &b, uint32_t flags);

	// the authorization text as MRIM carries it: base64 of {u32 2, LPS nick, LPS text (UTF-16LE)}
	bytes_t authBlob(const wchar_t *reason);
	CMStringW authText(const bytes_t &raw, uint32_t flags);

	// "e-mail;nick;e-mail;nick;" -> one contact per line
	CMStringW contactsText(const CMStringW &s);

	// "Name@Mail.ru" -> "name@mail.ru", "name" -> "name@mail.ru": the server refuses a mixed-case login
	CMStringA normalize(const char *login);
	CMStringA normalize(const wchar_t *login);

	bool hasPrefix(const bytes_t &utf16, const char *ascii);
}

// an offline message as the server stores it: mail headers (From, Date, X-MRIM-Flags) and a text body
struct MrimOfflineMessage
{
	CMStringA from;
	uint32_t flags = 0;
	time_t time = 0;
	bytes_t text;

	bool parse(const bytes_t &mail);
};
