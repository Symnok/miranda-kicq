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

/////////////////////////////////////////////////////////////////////////////////////////
// buffers

MrimWriter& MrimWriter::lpsW(const wchar_t *s)
{
	return lps(MrimText::toUtf16(s));
}

MrimWriter& MrimWriter::lps1251(const wchar_t *s)
{
	return lps(MrimText::toCp1251(s));
}

uint32_t MrimReader::u32()
{
	if (remaining() < 4) {
		m_bBad = true;
		m_p = m_d.size();
		return 0;
	}
	uint32_t v = 0;
	for (int i = 0; i < 4; i++)
		v |= uint32_t((uint8_t)m_d[m_p + i]) << (8 * i);
	m_p += 4;
	return v;
}

bytes_t MrimReader::raw(size_t n)
{
	if (remaining() < n) {
		m_bBad = true;
		m_p = m_d.size();
		return bytes_t();
	}
	bytes_t res(m_d.substr(m_p, n));
	m_p += n;
	return res;
}

CMStringA MrimReader::lpsA()
{
	bytes_t b(lps());
	return CMStringA(b.data(), (int)b.size());
}

/////////////////////////////////////////////////////////////////////////////////////////
// text

CMStringW MrimText::fromCp1251(const bytes_t &b)
{
	if (b.empty())
		return CMStringW();
	int n = MultiByteToWideChar(1251, 0, b.data(), (int)b.size(), nullptr, 0);
	CMStringW res;
	MultiByteToWideChar(1251, 0, b.data(), (int)b.size(), res.GetBuffer(n), n);
	res.ReleaseBuffer(n);
	return res;
}

bytes_t MrimText::toCp1251(const wchar_t *s)
{
	int len = (int)mir_wstrlen(s);
	if (len == 0)
		return bytes_t();
	int n = WideCharToMultiByte(1251, 0, s, len, nullptr, 0, nullptr, nullptr);
	bytes_t res(n, 0);
	WideCharToMultiByte(1251, 0, s, len, &res[0], n, nullptr, nullptr);
	return res;
}

CMStringW MrimText::fromUtf16(const bytes_t &b)
{
	int n = int(b.size() / 2);
	CMStringW res;
	if (n > 0) {
		memcpy(res.GetBuffer(n), b.data(), n * sizeof(wchar_t));
		res.ReleaseBuffer(n);
	}
	// a trailing zero some clients put at the end
	while (!res.IsEmpty() && res[res.GetLength() - 1] == 0)
		res.Truncate(res.GetLength() - 1);
	return res;
}

bytes_t MrimText::toUtf16(const wchar_t *s)
{
	return bytes_t((const char *)s, mir_wstrlen(s) * sizeof(wchar_t));
}

// Latin, Cyrillic and most other text has high bytes 0x00-0x05 in UTF-16LE; CP1251 text never has them
CMStringW MrimText::decodeUser(const bytes_t &t)
{
	if (t.empty())
		return CMStringW();
	if (t.size() % 2 == 0) {
		size_t low = 0;
		for (size_t i = 1; i < t.size(); i += 2)
			if ((uint8_t)t[i] <= 0x05)
				low++;
		if (low * 2 >= t.size() / 2)
			return fromUtf16(t);
	}
	return fromCp1251(t);
}

CMStringW MrimText::decodeText(const bytes_t &t, uint32_t flags)
{
	if (flags & MESSAGE_FLAG_CP1251)
		return fromCp1251(t);
	if ((flags & MESSAGE_FLAG_v1p16) && t.size() % 2 == 0)
		return fromUtf16(t);
	return decodeUser(t);
}

bytes_t MrimText::authBlob(const wchar_t *reason)
{
	CMStringW text(reason);
	text.Trim();
	if (text.IsEmpty())
		text = L"Please authorize me";

	MrimWriter b;
	b.u32(2).lpsA("").lpsW(text);
	ptrA szBase64(mir_base64_encode(b.data().data(), b.data().size()));
	return bytes_t(szBase64.get());
}

CMStringW MrimText::authText(const bytes_t &raw, uint32_t flags)
{
	CMStringA szRaw(raw.data(), (int)raw.size());
	szRaw.Trim();

	size_t len = 0;
	mir_ptr<char> blob((char *)mir_base64_decode(szRaw, &len));
	if (!blob || len < 4)
		return CMStringW();

	bytes_t data(blob.get(), len);
	MrimReader b(data);
	b.u32();
	b.lps(); // nick
	bytes_t t(b.lps());
	if (b.bad())
		return CMStringW();
	if (flags & MESSAGE_FLAG_CP1251)
		return fromCp1251(t);
	return (flags & MESSAGE_FLAG_v1p16) ? fromUtf16(t) : decodeUser(t);
}

CMStringW MrimText::contactsText(const CMStringW &s)
{
	CMStringW res(TranslateT("Contacts:"));
	CMStringW mail, nick;
	int part = 0;
	for (int pos = 0; pos < s.GetLength();) {
		int end = s.Find(';', pos);
		if (end == -1)
			end = s.GetLength();
		CMStringW item(s.Mid(pos, end - pos));
		item.Trim();
		if (part++ % 2 == 0)
			mail = item;
		else
			res.AppendFormat(L"\r\n%s <%s>", item.c_str(), mail.c_str());
		pos = end + 1;
	}
	return res;
}

CMStringA MrimText::normalize(const char *login)
{
	CMStringA s(login);
	s.Trim();
	s.MakeLower();
	if (!s.IsEmpty() && s.Find('@') == -1)
		s += "@mail.ru";
	return s;
}

CMStringA MrimText::normalize(const wchar_t *login)
{
	return normalize(T2Utf(login).get());
}

bool MrimText::hasPrefix(const bytes_t &utf16, const char *ascii)
{
	size_t n = strlen(ascii);
	if (utf16.size() < n * 2)
		return false;
	for (size_t i = 0; i < n; i++)
		if (utf16[i * 2] != ascii[i] || utf16[i * 2 + 1] != 0)
			return false;
	return true;
}

/////////////////////////////////////////////////////////////////////////////////////////
// offline messages (RFC 822 text)

static bool splitHead(const CMStringA &s, CMStringA &head, CMStringA &body)
{
	int i = s.Find("\r\n\r\n"), skip = 4;
	int j = s.Find("\n\n");
	if (i < 0 || (j >= 0 && j < i)) {
		i = j;
		skip = 2;
	}
	if (i < 0)
		return false;
	head = s.Left(i);
	body = s.Mid(i + skip);
	return true;
}

typedef std::map<std::string, CMStringA> Headers;

static Headers parseHeaders(const CMStringA &head)
{
	Headers h;
	std::string last;
	for (int pos = 0; pos < head.GetLength();) {
		int end = head.Find('\n', pos);
		if (end == -1)
			end = head.GetLength();
		CMStringA line(head.Mid(pos, end - pos));
		pos = end + 1;
		line.TrimRight("\r");

		if (!line.IsEmpty() && (line[0] == ' ' || line[0] == '\t') && !last.empty()) {
			line.Trim();
			h[last] += " " + line;
			continue;
		}
		int c = line.Find(':');
		if (c > 0) {
			CMStringA key(line.Left(c));
			key.Trim();
			key.MakeLower();
			last = key.c_str();
			CMStringA val(line.Mid(c + 1));
			val.Trim();
			h[last] = val;
		}
	}
	return h;
}

static CMStringA header(const Headers &h, const char *key)
{
	auto it = h.find(key);
	return it == h.end() ? CMStringA() : it->second;
}

static CMStringA param(const CMStringA &type, const char *name)
{
	CMStringA low(type);
	low.MakeLower();
	int i = low.Find(name);
	if (i == -1)
		return CMStringA();
	i = low.Find('=', i);
	if (i == -1)
		return CMStringA();
	CMStringA v(type.Mid(i + 1));
	v.Trim();
	if (!v.IsEmpty() && v[0] == '"') {
		int e = v.Find('"', 1);
		return v.Mid(1, e == -1 ? v.GetLength() - 1 : e - 1);
	}
	int e = v.Find(';');
	if (e != -1)
		v.Truncate(e);
	v.Trim();
	return v;
}

static const char *g_months[] = { "jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec" };

// "Sat, 30 Nov 2026 12:34:56 +0300"; without a zone the time is Moscow's
static time_t parseDate(const CMStringA &d)
{
	CMStringA s(d);
	int comma = s.Find(',');
	if (comma != -1)
		s.Delete(0, comma + 1);
	s.Trim();

	char mon[8] = {}, zone[16] = {};
	int day, year, hh, mm, ss = 0;
	int n = sscanf(s, "%d %3s %d %d:%d:%d %15s", &day, mon, &year, &hh, &mm, &ss, zone);
	if (n < 5)
		return 0;

	int month = -1;
	for (int i = 0; i < 12; i++)
		if (!_stricmp(mon, g_months[i]))
			month = i;
	if (month < 0)
		return 0;

	struct tm tm = {};
	tm.tm_year = year - 1900;
	tm.tm_mon = month;
	tm.tm_mday = day;
	tm.tm_hour = hh;
	tm.tm_min = mm;
	tm.tm_sec = ss;
	time_t t = _mkgmtime(&tm);
	if (t == -1)
		return 0;

	int offset = 3 * 3600; // Moscow
	if (n >= 7 && (zone[0] == '+' || zone[0] == '-') && strlen(zone) >= 5) {
		int v = atoi(zone + 1);
		offset = (v / 100) * 3600 + (v % 100) * 60;
		if (zone[0] == '-')
			offset = -offset;
	}
	else if (n >= 7 && (!_stricmp(zone, "GMT") || !_stricmp(zone, "UTC")))
		offset = 0;
	return t - offset;
}

static bool base64(const CMStringA &text, bytes_t &out)
{
	CMStringA s;
	for (int i = 0; i < text.GetLength(); i++)
		if (!isspace((uint8_t)text[i]))
			s.AppendChar(text[i]);

	size_t len = 0;
	mir_ptr<char> p((char *)mir_base64_decode(s, &len));
	if (!p)
		return false;
	out.assign(p.get(), len);
	return true;
}

bool MrimOfflineMessage::parse(const bytes_t &mail)
{
	CMStringA all(mail.data(), (int)mail.size()), head, body;
	if (!splitHead(all, head, body))
		return false;

	Headers h(parseHeaders(head));
	from = header(h, "from");
	int lt = from.Find('<'), gt = from.Find('>');
	if (lt != -1 && gt > lt)
		from = from.Mid(lt + 1, gt - lt - 1);
	from.Trim();

	CMStringA szFlags(header(h, "x-mrim-flags"));
	flags = szFlags.IsEmpty() ? 0 : strtoul(szFlags, nullptr, 16);
	time = parseDate(header(h, "date"));

	CMStringA type(header(h, "content-type"));
	if (type.IsEmpty())
		type = "text/plain";
	CMStringA typeLow(type);
	typeLow.MakeLower();
	Headers partHeaders(h);

	if (typeLow.Find("multipart/") != -1) {
		CMStringA boundary(param(type, "boundary"));
		if (boundary.IsEmpty())
			return false;

		CMStringA sep("--" + boundary);
		bool bFound = false;
		for (int pos = 0; !bFound;) {
			int start = body.Find(sep, pos);
			if (start == -1)
				break;
			start += sep.GetLength();
			int end = body.Find(sep, start);
			CMStringA part(body.Mid(start, (end == -1 ? body.GetLength() : end) - start));
			pos = start;
			if (part.Left(2) == "\r\n")
				part.Delete(0, 2);
			else if (part.Left(1) == "\n")
				part.Delete(0, 1);

			CMStringA ph, pb;
			if (!splitHead(part, ph, pb))
				continue;
			Headers hh(parseHeaders(ph));
			CMStringA pt(header(hh, "content-type"));
			pt.MakeLower();
			if (pt.Find("text/plain") != -1) {
				pb.TrimRight("\r\n");
				body = pb;
				partHeaders = hh;
				typeLow = pt;
				bFound = true;
			}
		}
		if (!bFound)
			return false;
	}

	CMStringA cte(header(partHeaders, "content-transfer-encoding"));
	cte.MakeLower();

	if (typeLow.Find("x-mrim-auth-req") != -1) {
		CMStringA blob(body);
		blob.Trim();
		text.assign(blob.c_str(), blob.GetLength()); // base64 blob, as a live request
		flags |= MESSAGE_FLAG_AUTHORIZE;
		return true;
	}

	bytes_t raw(body.c_str(), body.GetLength());
	if (typeLow.Find("utf-16") != -1 || cte.Find("base64") != -1)
		if (!base64(body, raw))
			return false;

	if (typeLow.Find("utf-16") != -1)
		flags = (flags | MESSAGE_FLAG_v1p16) & ~MESSAGE_FLAG_CP1251;
	else if (typeLow.Find("1251") != -1)
		flags = (flags | MESSAGE_FLAG_CP1251) & ~MESSAGE_FLAG_v1p16;
	else if (typeLow.Find("utf-8") != -1) {
		raw.push_back(0);
		raw = MrimText::toUtf16(Utf2T(raw.c_str()));
		flags = (flags | MESSAGE_FLAG_v1p16) & ~MESSAGE_FLAG_CP1251;
	}
	text = raw;
	return true;
}
