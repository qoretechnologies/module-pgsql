/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file PgsqlProcessDefaults.h connections that take no value from the process */
/*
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
    Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
*/

#ifndef _QORE_PGSQL_PROCESSDEFAULTS_H
#define _QORE_PGSQL_PROCESSDEFAULTS_H

#include <qore/Qore.h>
#include <qore/QoreSandboxManager.h>

#include "PgsqlRedact.h"

#include <libpq-fe.h>

#include <strings.h>
#ifndef _WIN32
#include <pwd.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

//! Connections that take no value from the process
/** libpq completes a connection string with values of the process that it runs in: environment variables, the user's
    password file, service file, client certificate and key, and Kerberos ticket, and the name of the system user.
    Those belong to the host.  A connection that sandboxed code, or code acting for it, has configured gets every option
    that libpq would complete explicitly instead.  Restricting parse options without a sandbox do not change anything.

    What the process demands of a connection keeps holding for these connections too: a value of the process that can
    only make a connection stricter is used, see ProcessRequirements.

    The code that configured the connection decides, not the code that opens it, so all connections of a pool and
    every reconnect are made in the same way.  Code that opens connections with the values of somebody else sets the
    NoProcessDefaults option for the same effect.
*/
namespace qore_pgsql_defaults {
//! a path that cannot exist: libpq looks for a file in the user's home directory if an option is empty
constexpr const char* NoFile = "/dev/null/none";

//! the datasource option for a connection that takes no value from the process, whoever configured it
constexpr const char* NoProcessDefaults = "no-process-defaults";

//! Reads a value of the no-process-defaults option
/** An option in a datasource string is text, which the conversions of Qore do not read as a boolean, so the text is read
    here; a value with no clear meaning is an error, as it would otherwise decide which login is used.

    @param v the value: a boolean, 0 or 1, or one of these texts in any case: true, false, yes, no, on, off, 1, 0
    @param on set to the value of the option
    @param xsink exception sink

    @return 0 for OK, -1 if an exception was raised
*/
static inline int parse_no_process_defaults(const QoreValue& v, bool& on, ExceptionSink* xsink) {
    switch (v.getType()) {
        case NT_NOTHING:
            on = false;
            return 0;
        case NT_BOOLEAN:
            on = v.getAsBool();
            return 0;
        case NT_INT: {
            int64 i = v.getAsBigInt();
            if (i == 0 || i == 1) {
                on = i;
                return 0;
            }
            break;
        }
        case NT_STRING: {
            QoreStringDataHelper value(v);
            QoreString str(value.c_str(), value.size(), value.getEncoding());
            str.trim();
            static const char* const on_text[] = {"true", "yes", "on", "1"};
            static const char* const off_text[] = {"false", "no", "off", "0"};
            for (const char* t : on_text) {
                if (!strcasecmp(str.c_str(), t)) {
                    on = true;
                    return 0;
                }
            }
            for (const char* t : off_text) {
                if (!strcasecmp(str.c_str(), t)) {
                    on = false;
                    return 0;
                }
            }
            break;
        }
        default:
            break;
    }
    // the value is not shown, as it can be a part of a datasource string that was split in another way than intended
    xsink->raiseException("DBI:PGSQL:OPTION-ERROR", "the value of the '%s' option must be a boolean or one of the "
        "texts true, false, yes, no, on, off, 1 and 0", NoProcessDefaults);
    return -1;
}

//! Determines if the options of a datasource ask for a connection that takes no value from the process
/** The name of the option is compared without regard to case, as setOption() and the DBI layer do.  If it is given more
    than once in different spellings, one true value is enough.

    @param opts the options of the datasource; can be nullptr
    @param on set to true if the connection must not take any value from the process
    @param xsink exception sink

    @return 0 for OK, -1 if an exception was raised
*/
static inline int wants_no_process_defaults(const QoreHashNode* opts, bool& on, ExceptionSink* xsink) {
    on = false;
    if (opts) {
        ConstHashIterator hi(opts);
        while (hi.next()) {
            if (!strcasecmp(hi.getKey(), NoProcessDefaults)) {
                bool value;
                if (parse_no_process_defaults(hi.get(), value, xsink)) {
                    return -1;
                }
                on = on || value;
            }
        }
    }
    return 0;
}

using OptionsHolder = std::unique_ptr<PQconninfoOption, decltype(&PQconninfoFree)>;

#ifdef _QORE_HAS_DATASOURCE_CHOOSER_CALLER_DOMAINS
//! Returns true if sandboxed code, or code acting for it, made an entry of the record of a datasource
/** Code of a library module that sandboxed code called is recorded with the sandbox of its caller.  A sandbox that
    permits uncontrolled APIs does not count, as its code can read the values of the process itself, unless the code (or
    the code that it acted for) is restricted from them.

    Trusted code in a system-policy call (SandboxManager::callWithSystemPolicy()) acts as the system and is not
    sandboxed, so the policy of the entry decides: QoreModuleCommandRestrictions::isSandboxed() sees the caller beyond
    such a call.
*/
static inline bool is_sandboxed_chooser(const QoreDatasourceConnectChoosers& choosers, size_t i,
        ExceptionSink* xsink) {
    // a record that cannot be read is never a permission
    QoreModuleCommandRestrictions r;
    QoreParseOptions caller;
    if (!choosers.getRestrictions(i, r) || !choosers.getCallerDomainRestrictions(i, caller)
        || !choosers.allowsUncontrolledApis(i)) {
        return true;
    }
    ReferenceHolder<QoreSandboxManager> sm(choosers.getPolicyManagerRef(i), xsink);
    if (!sm) {
        return false;
    }
    // libpq reads the environment and files
    QoreParseOptions restricting(PO_NO_EXTERNAL_INFO);
    restricting |= QoreParseOptions(PO_NO_FILESYSTEM);
    return r.hasAny(restricting) || caller.hasAny(restricting);
}
#endif

//! Determines if the connection may use values of the process
/** @param host_values set to false if the connection must not take any value from the process

    @return 0 for OK, -1 if an exception was raised
*/
static inline int check_chooser(const Datasource* ds, bool& host_values, ExceptionSink* xsink) {
    host_values = false;
    {
        // the code that configured the connection can also say so; Datasource::getOptionHash() has another form when
        // the datasource is open, as it is when the driver connects again
        bool on;
        if (wants_no_process_defaults(ds->getConnectOptions(), on, xsink)) {
            return -1;
        }
        if (on) {
            return 0;
        }
    }
#if defined(_QORE_HAS_DATASOURCE_CONNECT_CHOOSERS) && defined(_QORE_HAS_DATASOURCE_CHOOSER_CALLER_DOMAINS)
    QoreDatasourceConnectChoosers choosers;
    if (ds->getConnectChoosers(choosers, xsink)) {
        return -1;
    }
    size_t num = choosers.size();
    for (size_t i = 0; i < num; ++i) {
        if (is_sandboxed_chooser(choosers, i, xsink)) {
            return 0;
        }
    }
    // a datasource always has a creator
    host_values = num > 0;
#elif defined(_QORE_HAS_SANDBOX_UNCONTROLLED_API_POLICY)
    // a Qore library without the record: the code that opens the connection decides
    host_values = qore_sandbox_allows_uncontrolled_apis(QoreSandboxManagerHelper::Policy);
#else
    host_values = true;
#endif
    return 0;
}

//! Checks that a connection without values of the process has the values that it needs
/** @return 0 for OK, -1 if an exception was raised
*/
static inline int check_values(const Datasource* ds, ExceptionSink* xsink) {
    auto missing = [](const char* v) { return !v || !*v; };
    const char* opt = missing(ds->getUsername()) ? "user"
        : missing(ds->getDBName()) ? "db"
        : missing(ds->getHostName()) ? "host"
        : nullptr;
    if (opt) {
        xsink->raiseException("DBI:PGSQL:OPTION-ERROR", "the connection has no '%s' value, which must be given, as "
            "the connection cannot use the defaults of the process", opt);
        return -1;
    }
    // libpq reads the service file whenever this variable is set, and no option prevents it
    if (getenv("PGSERVICE")) {
        xsink->raiseException("DBI:PGSQL:OPTION-ERROR", "the PGSERVICE environment variable is set, which the "
            "PostgreSQL client library applies to every connection of the process, so a connection that cannot use "
            "the defaults of the process cannot be made");
        return -1;
    }
    return 0;
}

//! What the process demands of every connection
/** The environment of the process can demand TLS, the verification of the server's certificate, a minimum TLS version,
    channel binding, or certain login methods.  Such a value holds for every connection, as without it a login would be
    sent where the process does not allow it.  Only a value that is stricter than the compiled-in one is used, and one
    that cannot be read is never ignored: the connection is refused.  None of these values is a login of the process; an
    error does not give any value.
*/
class ProcessRequirements {
public:
    //! Reads the environment
    /** @param options the options of the libpq that is loaded, with the values that the connection has itself; a
            variable that it does not know has no effect

        @return 0 for OK, -1 if an exception was raised
    */
    int init(const PQconninfoOption* options, ExceptionSink* xsink) {
        socket = is_socket(getOwn(options, "host"), getOwn(options, "hostaddr"));
        bool have_auth = false;
        // trusted certificates of the connection replace those of the process and their revocation lists
        const char* own_root = getOwn(options, "sslrootcert");
        const char* root = own_root ? own_root : get("PGSSLROOTCERT");
        // the certificates of the system instead of a file; libpq raises the default mode with it
        bool system = root && PQlibVersion() >= 160000 && !strcmp(root, "system");
        size_t mode = SslModePrefer;
        for (const PQconninfoOption* p = options; p->keyword; ++p) {
            if (!strcmp(p->keyword, "sslmode")) {
                const char* v = getenv("PGSSLMODE");
                if (!v) {
                    // libpq reads the old variable too
                    const char* old = getenv("PGREQUIRESSL");
                    v = old && *old == '1' ? "require" : system ? "verify-full" : nullptr;
                }
                if (own_root && system && !p->val) {
                    v = "verify-full";
                }
                if (setStricter(*p, "PGSSLMODE", v, SslModes, false, xsink)) {
                    return -1;
                }
                auto i = values.find(p->keyword);
                size_t own;
                if (p->val && find(SslModes, p->val, false, own)) {
                    // the stricter one of the mode of the connection and the one that the process demands
                    if (i != values.end() && find(SslModes, i->second.c_str(), false, mode) && mode > own) {
                        continue;
                    }
                    values.erase(p->keyword);
                    mode = own;
                } else if (i != values.end()) {
                    find(SslModes, i->second.c_str(), false, mode);
                }
            } else if (!strcmp(p->keyword, "ssl_min_protocol_version")) {
                // an empty value is the same as no value for libpq
                if (setStricter(*p, "PGSSLMINPROTOCOLVERSION", get("PGSSLMINPROTOCOLVERSION"), TlsVersions, true,
                    xsink)) {
                    return -1;
                }
            } else if (!strcmp(p->keyword, "channel_binding")) {
                if (setStricter(*p, "PGCHANNELBINDING", getenv("PGCHANNELBINDING"), ChannelBinding, false, xsink)) {
                    return -1;
                }
            } else if (!strcmp(p->keyword, "gssencmode")) {
                const char* v = getenv("PGGSSENCMODE");
                size_t pos;
                if (v && !find(GssModes, v, false, pos)) {
                    return raiseUnknown("PGGSSENCMODE", xsink);
                }
                // the encryption needs the Kerberos ticket of the process
                if (v && pos == GssModeRequire) {
                    return raiseImpossible("PGGSSENCMODE", xsink);
                }
            } else if (!strcmp(p->keyword, "require_auth")) {
                have_auth = true;
                if (setAuth(get("PGREQUIREAUTH"), xsink)) {
                    return -1;
                }
            } else if (!strcmp(p->keyword, "requirepeer")) {
                // the owner of the server that listens on a UNIX socket
                if (const char* v = get("PGREQUIREPEER")) {
                    values[p->keyword] = v;
                }
            }
        }
        // over a local socket, a server can accept the system user of the process, which it reads from the socket, as
        // the login; client libraries before PostgreSQL 16 cannot demand another one
        if (socket && !have_auth) {
            xsink->raiseException("DBI:PGSQL:OPTION-ERROR", "a connection that cannot use the defaults of the process "
                "cannot be made to a local socket with this version of the PostgreSQL client library: give the "
                "address 127.0.0.1 as the host");
            return -1;
        }
        // libpq verifies the server's certificate if there are trusted ones, also with "require"
        if (!own_root && (mode >= SslModeRequire || system)) {
            setFile("sslrootcert", root);
            setFile("sslcrl", get("PGSSLCRL"));
            setFile("sslcrldir", get("PGSSLCRLDIR"));
        }
        return 0;
    }

    //! Returns true if the process demands something for the option, also if the connection has a value itself
    /** @param value the value to use, or nullptr to leave the option out: libpq then uses its own file, if there is one
    */
    bool get(const char* keyword, const char*& value) const {
        auto i = values.find(keyword);
        if (i == values.end()) {
            return false;
        }
        value = i->second.empty() ? nullptr : i->second.c_str();
        return true;
    }

    //! Adds the values that a message of libpq can give to the values that are masked
    void addSecrets(qore_pgsql_redact::secret_list_t& secrets) const {
        using qore_pgsql_redact::SecretKind;
        for (const char* key : {"sslrootcert", "sslcrl", "sslcrldir", "requirepeer"}) {
            auto i = values.find(key);
            if (i != values.end() && i->second != "system") {
                qore_pgsql_redact::add_secret(secrets, i->second, SecretKind::Exact);
            }
        }
        if (!values.count("sslrootcert")) {
            return;
        }
        // the files in the user's home directory, which libpq finds with either of these, depending on its version
        std::vector<std::string> homes;
        if (const char* home = get("HOME")) {
            homes.push_back(home);
        }
#ifndef _WIN32
        struct passwd pwd;
        struct passwd* result = nullptr;
        std::vector<char> buf(16384);
        if (!getpwuid_r(geteuid(), &pwd, buf.data(), buf.size(), &result) && result && result->pw_dir) {
            homes.push_back(result->pw_dir);
        }
#endif
        for (const std::string& home : homes) {
            for (const char* file : {"/.postgresql/root.crt", "/.postgresql/root.crl"}) {
                qore_pgsql_redact::add_secret(secrets, home + file, SecretKind::Exact);
            }
        }
    }

private:
    using words_t = std::vector<const char*>;

    // the values that libpq knows, from the weakest to the strictest
    static inline const words_t SslModes = {"disable", "allow", "prefer", "require", "verify-ca", "verify-full"};
    static constexpr size_t SslModePrefer = 2;
    static constexpr size_t SslModeRequire = 3;
    static inline const words_t TlsVersions = {"TLSv1", "TLSv1.1", "TLSv1.2", "TLSv1.3"};
    static inline const words_t ChannelBinding = {"disable", "prefer", "require"};
    static inline const words_t GssModes = {"disable", "prefer", "require"};
    static constexpr size_t GssModeRequire = 2;
    // login methods; the first two need the login of the process
    static inline const words_t Methods = {"gss", "sspi", "password", "md5", "scram-sha-256", "oauth", "none"};
    static constexpr size_t NumProcessMethods = 2;
    // no login at all: the server asked for nothing
    static constexpr size_t MethodNone = 6;

    // the values to use; an empty one means that the option is left out
    std::map<std::string, std::string> values;

    // true if the connection can be made to a local socket
    bool socket = false;

    // returns true if libpq can use a local socket for the lists of hosts and addresses: for a path or an abstract
    // name, or for an element without a value, unless it has an address
    static bool is_socket(const char* host, const char* hostaddr) {
        auto split = [](const char* v) {
            std::vector<std::string> rv(1);
            for (; v && *v; ++v) {
                if (*v == ',') {
                    rv.emplace_back();
                } else {
                    rv.back() += *v;
                }
            }
            return rv;
        };
        std::vector<std::string> hosts = split(host);
        std::vector<std::string> addrs = split(hostaddr);
        for (size_t i = 0; i < std::max(hosts.size(), addrs.size()); ++i) {
            if (i < addrs.size() && !addrs[i].empty()) {
                continue;
            }
            if (i >= hosts.size() || hosts[i].empty() || hosts[i][0] == '/' || hosts[i][0] == '@') {
                return true;
            }
        }
        return false;
    }

    // returns the value of a variable that is set and not empty
    static const char* get(const char* var) {
        const char* v = getenv(var);
        return v && *v ? v : nullptr;
    }

    // returns the value of an option that the connection has itself and that is not empty
    static const char* getOwn(const PQconninfoOption* options, const char* keyword) {
        for (const PQconninfoOption* p = options; p->keyword; ++p) {
            if (!strcmp(p->keyword, keyword)) {
                return p->val && *p->val ? p->val : nullptr;
            }
        }
        return nullptr;
    }

    static bool find(const words_t& words, const char* v, bool nocase, size_t& pos) {
        for (pos = 0; pos < words.size(); ++pos) {
            if (!(nocase ? strcasecmp(v, words[pos]) : strcmp(v, words[pos]))) {
                return true;
            }
        }
        return false;
    }

    static int raiseUnknown(const char* var, ExceptionSink* xsink) {
        xsink->raiseException("DBI:PGSQL:OPTION-ERROR", "the %s environment variable has a value that is not known, so "
            "it is not known what the process demands of its connections, and a connection that cannot use the "
            "defaults of the process cannot be made", var);
        return -1;
    }

    static int raiseImpossible(const char* var, ExceptionSink* xsink) {
        xsink->raiseException("DBI:PGSQL:OPTION-ERROR", "the %s environment variable demands a login of the process, "
            "so a connection that cannot use the defaults of the process cannot be made", var);
        return -1;
    }

    // uses the value of the process if it is stricter than the compiled-in one
    int setStricter(const PQconninfoOption& opt, const char* var, const char* v, const words_t& words, bool nocase,
            ExceptionSink* xsink) {
        if (!v) {
            return 0;
        }
        size_t pos, compiled;
        if (!find(words, v, nocase, pos)) {
            return raiseUnknown(var, xsink);
        }
        if (!opt.compiled || !find(words, opt.compiled, nocase, compiled) || pos > compiled) {
            values[opt.keyword] = words[pos];
        }
        return 0;
    }

    void setFile(const char* keyword, const char* v) {
        values[keyword] = v ? v : "";
    }

    // the login methods that the process demands, without those that need the login of the process
    int setAuth(const char* v, ExceptionSink* xsink) {
        if (!v) {
            if (socket) {
                values["require_auth"] = "!gss,!sspi,!none";
            }
            return 0;
        }
        std::vector<bool> given(Methods.size());
        bool negated = *v == '!';
        std::string text(v);
        for (size_t start = 0; start <= text.size();) {
            size_t end = std::min(text.find(',', start), text.size());
            std::string word = text.substr(start, end - start);
            start = end + 1;
            size_t pos;
            // libpq accepts either methods or excluded methods, each once
            if ((!word.empty() && word[0] == '!') != negated
                || !find(Methods, word.c_str() + (negated ? 1 : 0), false, pos) || given[pos]) {
                return raiseUnknown("PGREQUIREAUTH", xsink);
            }
            given[pos] = true;
        }
        std::string rv;
        for (size_t i = 0; i < Methods.size(); ++i) {
            // the methods of the process are always excluded, and over a local socket a connection without a login
            if (i < NumProcessMethods || (socket && i == MethodNone) ? negated : given[i]) {
                rv += rv.empty() ? "" : ",";
                rv += negated ? "!" : "";
                rv += Methods[i];
            }
        }
        if (rv.empty()) {
            return raiseImpossible("PGREQUIREAUTH", xsink);
        }
        values["require_auth"] = rv;
        return 0;
    }
};

//! Returns the value of an option that the connection string does not have, or nullptr to leave it out
static inline const char* get_value(const PQconninfoOption& opt) {
    // the client's credentials: a file that is not given is looked for in the user's home directory
    if (!strcmp(opt.keyword, "passfile") || !strcmp(opt.keyword, "sslcert") || !strcmp(opt.keyword, "sslkey")
        || !strcmp(opt.keyword, "sslrootcert") || !strcmp(opt.keyword, "sslcrl")) {
        return NoFile;
    }
    if (!strcmp(opt.keyword, "sslcertmode") || !strcmp(opt.keyword, "gssencmode")) {
        return "disable";
    }
    // no login with the Kerberos ticket or the Windows login of the process
    if (!strcmp(opt.keyword, "require_auth")) {
        return "!gss,!sspi";
    }
    // client libraries before PostgreSQL 16 do not have the option above: no ticket is issued for this service
    if (!strcmp(opt.keyword, "krbsrvname")) {
        return "none";
    }
    // options that do not accept an empty value
    if (!strcmp(opt.keyword, "connect_timeout")) {
        return "0";
    }
    if (!strcmp(opt.keyword, "min_protocol_version") || !strcmp(opt.keyword, "max_protocol_version")) {
        return "3.0";
    }
    // reported in check_values(): any value, also an empty one, makes libpq read the service file
    if (!strcmp(opt.keyword, "service")) {
        return nullptr;
    }
    if (opt.compiled) {
        return opt.compiled;
    }
    // an empty value keeps libpq from reading the environment variable of the option
    return opt.envvar ? "" : nullptr;
}

//! Adds every option that libpq would complete from the process to a connection string
/** @param secrets the values that are masked in messages; the values of the process that are used are added

    @return 0 for OK, -1 if an exception was raised
*/
static inline int close_conninfo(QoreString& conninfo, qore_pgsql_redact::secret_list_t& secrets,
        ExceptionSink* xsink) {
    char* err = nullptr;
    // the options of the libpq that is loaded, with the values of the string only
    OptionsHolder options(PQconninfoParse(conninfo.c_str(), &err), PQconninfoFree);
    if (!options) {
        // the parse error can quote the connection string, which can contain the password
        xsink->raiseException("DBI:PGSQL:ERROR", "invalid PostgreSQL connection parameters%s",
            err ? "" : ": out of memory");
        if (err) {
            PQfreemem(err);
        }
        return -1;
    }
    ProcessRequirements required;
    if (required.init(options.get(), xsink)) {
        return -1;
    }
    required.addSecrets(secrets);
    for (const PQconninfoOption* p = options.get(); p->keyword; ++p) {
        const char* value;
        if (!required.get(p->keyword, value)) {
            if (p->val) {
                continue;
            }
            value = get_value(*p);
        }
        if (value) {
            conninfo.sprintf(" %s='", p->keyword);
            for (; *value; ++value) {
                if (*value == '\\' || *value == '\'') {
                    conninfo.concat('\\');
                }
                conninfo.concat(*value);
            }
            conninfo.concat('\'');
        }
    }
    return 0;
}
}

#endif
