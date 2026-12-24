/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
    PgsqlRedact.h

    Qore Programming Language

    Copyright (C) 2026 Qore Technologies, s.r.o.

    This library is free software; you can redistribute it and/or
    modify it under the terms of the GNU Lesser General Public
    License as published by the Free Software Foundation; either
    version 2.1 of the License, or (at your option) any later version.

    This library is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
    Lesser General Public License for more details.

    You should have received a copy of the GNU Lesser General Public
    License along with this library; if not, write to the Free Software
    Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

#ifndef _QORE_PGSQL_REDACT_H
#define _QORE_PGSQL_REDACT_H

//! masks the connection values of a datasource (user name, password, database, host) in libpq and server messages
/** Messages of libpq and of the PostgreSQL server can name the connection's values: the role and the database
    (for example <tt>FATAL:  password authentication failed for user "xxx"</tt>, <tt>FATAL:  database "xxx" does
    not exist</tt>), the host (<tt>connection to server at "xxx" (10.0.0.1), port 5432 failed</tt>), or any of them
    where a statement names them (for example <tt>relation "xxx.t" does not exist</tt>).  Every occurrence of a value
    is replaced with MASK; the rest of the message is kept.

    How the values are matched:
    - every value is matched only where it is not a part of a longer name: a user name, database or password that
      starts or ends with a character of a PostgreSQL identifier (a letter, a digit, \c _, \c $ or a non-ASCII byte)
      is not matched where the text next to it is one of those characters too, and a host that starts or ends with a
      character of a host name or address (a letter, a digit, \c -, \c . or \c _) is not matched where the text next
      to it is one of those characters, so that a short value does not mask parts of other words or addresses (the
      host \c 10.0.0.1 does not mask a part of \c 10.0.0.12);
    - the password is matched exactly (PostgreSQL passwords are case-sensitive), and only if it is unlikely to be
      text of a message template (see password_maskable()): libpq and server messages are fixed, public templates,
      so masking a password that is also template text (for example \c 5432, \c password or \c authentication)
      would show the password to anyone who compares the message with its template.  libpq and the server do not
      show the password in their messages; it is masked where it can still occur, for example in SQL text or a
      name that a message repeats;
    - the user name and the database are matched without regard to the case of ASCII letters: the server shows a
      role or database name as it is stored, and a statement that names one without quotes refers to it folded to
      lower case; a value with a double quote is also matched with the double quote doubled, as the server quotes
      identifiers in its messages; a value that is longer than 63 bytes (NAMEDATALEN - 1) is also matched as the
      server truncates it, so that a message does not show its first 63 bytes;
    - the host is matched without regard to the case of ASCII letters (host names are not case-sensitive); every
      host of a multi-host list (\c host1,host2) is matched, and also with its port where the two are written
      together (\c host:port and <tt>[host]:port</tt>), so that the port does not remain next to the mask; a port
      on its own is not masked (for example in <tt>port 5432 failed</tt>), as port numbers are template text and
      are not credentials.

    Limits: a value that is a common word also masks that word where it stands alone in the message (for example a
    user named \c user masks \c user, which shows that the user is called that); letters other than ASCII letters
    are matched exactly; a value is only masked where it occurs as given (for example, not where the server shows
    only a part of it, or where libpq shows the address that a host name resolved to, which is not a value of the
    datasource).
*/

#include <algorithm>
#include <string>
#include <vector>

namespace qore_pgsql_redact {

//! the text that replaces a connection value in a message
static constexpr const char* MASK = "****";

//! how a value is matched
enum class SecretKind {
    //! matched exactly, as a whole identifier (the password)
    Exact,
    //! matched without regard to ASCII case, as a whole identifier (the user name and the database)
    Name,
    //! matched without regard to ASCII case, as a whole host name or address (the host, and the host with its port)
    Host,
};

//! a value to mask
struct Secret {
    std::string value;
    SecretKind kind;
};

typedef std::vector<Secret> secret_list_t;

//! returns true if \a c can be part of a PostgreSQL identifier (non-ASCII bytes can)
static inline bool is_name_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '$'
        || (static_cast<unsigned char>(c) & 0x80);
}

//! returns true if \a c can be part of a host name or a numeric address
static inline bool is_host_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.'
        || c == '_' || (static_cast<unsigned char>(c) & 0x80);
}

static inline bool is_boundary_char(SecretKind kind, char c) {
    return kind == SecretKind::Host ? is_host_char(c) : is_name_char(c);
}

static inline char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

//! adds a value to mask; empty values are ignored
static inline void add_secret(secret_list_t& secrets, const std::string& value, SecretKind kind) {
    if (value.empty()) {
        return;
    }
    for (const Secret& s : secrets) {
        if (s.kind == kind && s.value == value) {
            return;
        }
    }
    secrets.push_back({value, kind});
}

//! the longest name that the server keeps: NAMEDATALEN - 1 bytes; longer user and database names in the startup
//! packet and longer identifiers in statements are truncated to it
static constexpr size_t PG_MAX_NAME_LEN = 63;

//! returns \a value cut to at most \a max bytes at a UTF-8 character boundary
static inline std::string utf8_clip(const std::string& value, size_t max) {
    if (value.size() <= max) {
        return value;
    }
    size_t len = max;
    // a continuation byte (10xxxxxx) cannot start a character
    while (len && (static_cast<unsigned char>(value[len]) & 0xc0) == 0x80) {
        --len;
    }
    return value.substr(0, len);
}

//! adds a name with its double quotes doubled if it has one, as the server quotes it
static inline void add_name_forms(secret_list_t& secrets, const std::string& value) {
    add_secret(secrets, value, SecretKind::Name);
    if (value.find('"') != std::string::npos) {
        std::string quoted;
        quoted.reserve(value.size() + 4);
        for (char c : value) {
            quoted += c;
            if (c == '"') {
                quoted += '"';
            }
        }
        add_secret(secrets, quoted, SecretKind::Name);
    }
}

//! adds a name (a user name or a database), also as the server truncates a name that is longer than
//! PG_MAX_NAME_LEN bytes: at a character boundary (identifiers in statements), or at the byte limit (the user and
//! database names of the startup packet in some server versions)
static inline void add_name(secret_list_t& secrets, const std::string& value) {
    add_name_forms(secrets, value);
    if (value.size() > PG_MAX_NAME_LEN) {
        add_name_forms(secrets, utf8_clip(value, PG_MAX_NAME_LEN));
        add_name_forms(secrets, value.substr(0, PG_MAX_NAME_LEN));
    }
}

//! the shortest password that is masked; see password_maskable()
static constexpr size_t PASSWORD_MIN_MASK_LEN = 8;

//! returns true if the password can be masked without showing it, i.e. if it is unlikely to be text of a message
//! template
/** libpq and server messages are fixed, public templates: words made of letters and punctuation (for example
    \c password, \c authentication, \c does-not-exist), and numbers and addresses made of digits and punctuation (for
    example \c 5432, \c 127.0.0.1); a mask where template text was shows that the password is that text.  Template
    text is made of runs of letters only or digits only, separated by spaces and punctuation, also where it spans
    several words.  A password is therefore masked only if it:
    - has at least PASSWORD_MIN_MASK_LEN characters;
    - has a run of letters and digits (characters between spaces and punctuation, including \c _, \c - and \c .)
      that has both letters and digits.

    It is matched as a whole name, so a password that is a part of a longer word of a message is not masked either.

    Limits: a password without a single run that has both letters and digits (for example \c Summer_2024) is not
    masked; template words that mix letters and digits (for example \c UTF8, \c SQL_ASCII or \c x86_64) can make a
    password of template text maskable, for example <tt>UTF8 encoding</tt>; such a password is not a credible
    secret.
*/
static inline bool password_maskable(const std::string& pass) {
    if (pass.size() < PASSWORD_MIN_MASK_LEN) {
        return false;
    }
    bool letter = false, digit = false;
    for (char c : pass) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
            letter = true;
        } else if (c >= '0' && c <= '9') {
            digit = true;
        } else {
            // the end of a run
            letter = digit = false;
            continue;
        }
        if (letter && digit) {
            return true;
        }
    }
    return false;
}

//! splits a libpq list (ex: a multi-host list "h1,h2"); empty elements are kept, as libpq keeps them
static inline std::vector<std::string> split_list(const std::string& value) {
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        size_t comma = value.find(',', start);
        out.push_back(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return out;
}

//! adds the password if it can be masked without showing it (see password_maskable())
static inline void add_password(secret_list_t& secrets, const char* pass) {
    if (pass && password_maskable(pass)) {
        add_secret(secrets, pass, SecretKind::Exact);
    }
}

//! adds the hosts of a host value (a host, a multi-host list, or a UNIX socket directory) and each one with every
//! port given (\c host:port, <tt>[host]:port</tt>)
static inline void add_hosts(secret_list_t& secrets, const char* host, int port) {
    if (!host || !*host) {
        return;
    }
    add_secret(secrets, host, SecretKind::Host);
    for (const std::string& h : split_list(host)) {
        if (h.empty()) {
            continue;
        }
        add_secret(secrets, h, SecretKind::Host);
        if (port > 0) {
            std::string p = ":" + std::to_string(port);
            add_secret(secrets, h + p, SecretKind::Host);
            if (h.find(':') != std::string::npos) {
                add_secret(secrets, "[" + h + "]" + p, SecretKind::Host);
            }
        }
    }
}

//! adds a file path or service name resolved by libpq; empty values are ignored
static inline void add_path(secret_list_t& secrets, const char* path) {
    if (path && *path) {
        add_secret(secrets, path, SecretKind::Exact);
    }
}

//! sorts the values, longer values first (redact() does not depend on the order; this keeps the list stable)
static inline void sort_secrets(secret_list_t& secrets) {
    std::stable_sort(secrets.begin(), secrets.end(), [](const Secret& a, const Secret& b) {
        return a.value.size() > b.value.size();
    });
}

//! returns the values to mask for a connection: its user name, password, database and host
/** @param user the user name, may be null
    @param pass the password, may be null
    @param db the database name, may be null
    @param host the host: a host name, a numeric address, a UNIX socket directory or a multi-host list; may be null
    @param port the port, or 0 if none is given
*/
static inline secret_list_t get_secrets(const char* user, const char* pass, const char* db, const char* host,
        int port) {
    secret_list_t secrets;
    // a password that may be template text is not masked, as the mask would show it
    add_password(secrets, pass);
    if (user) {
        add_name(secrets, user);
    }
    if (db) {
        add_name(secrets, db);
    }
    add_hosts(secrets, host, port);
    sort_secrets(secrets);
    return secrets;
}

//! returns true if the text at \a pos matches \a s
static inline bool matches_at(const std::string& text, size_t pos, const Secret& s) {
    if (pos + s.value.size() > text.size()) {
        return false;
    }
    if (s.kind == SecretKind::Exact) {
        if (text.compare(pos, s.value.size(), s.value)) {
            return false;
        }
    } else {
        for (size_t i = 0; i < s.value.size(); ++i) {
            if (ascii_lower(text[pos + i]) != ascii_lower(s.value[i])) {
                return false;
            }
        }
    }
    // a value is matched only where it is not a part of a longer name
    if (is_boundary_char(s.kind, s.value.front()) && pos > 0 && is_boundary_char(s.kind, text[pos - 1])) {
        return false;
    }
    size_t end = pos + s.value.size();
    if (is_boundary_char(s.kind, s.value.back()) && end < text.size() && is_boundary_char(s.kind, text[end])) {
        return false;
    }
    return true;
}

//! replaces every occurrence of the values in \a text with MASK
/** Every occurrence of every value is found first, and each run of text covered by one or more occurrences
    (including values that overlap or follow each other, ex: "foo-bar" and "bar-baz" in "foo-bar-baz") is replaced
    with one MASK, so that no part of a value remains.

    @param text the text to redact
    @param secrets the values to mask, from get_secrets()
*/
static inline void redact(std::string& text, const secret_list_t& secrets) {
    if (secrets.empty() || text.empty()) {
        return;
    }
    std::vector<bool> masked(text.size(), false);
    bool any = false;
    for (size_t pos = 0; pos < text.size(); ++pos) {
        for (const Secret& s : secrets) {
            if (matches_at(text, pos, s)) {
                std::fill(masked.begin() + pos, masked.begin() + pos + s.value.size(), true);
                any = true;
            }
        }
    }
    if (!any) {
        return;
    }
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (!masked[i]) {
            out += text[i];
        } else if (!i || !masked[i - 1]) {
            out += MASK;
        }
    }
    text.swap(out);
}

} // namespace qore_pgsql_redact

#endif // _QORE_PGSQL_REDACT_H
