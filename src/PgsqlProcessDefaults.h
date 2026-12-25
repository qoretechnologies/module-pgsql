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

#include <libpq-fe.h>

#include <cstdlib>
#include <cstring>
#include <memory>

//! Connections that take no value from the process
/** libpq completes a connection string with values of the process that it runs in: environment variables, the user's
    password file, service file, client certificate and key, and Kerberos ticket, and the name of the system user.
    Those belong to the host.  A connection that sandboxed code, or code that may not read external information or files,
    has configured gets every option that libpq would complete explicitly instead.

    The code that configured the connection decides, not the code that opens it, so all connections of a pool and
    every reconnect are made in the same way.
*/
namespace qore_pgsql_defaults {
//! a path that cannot exist: libpq looks for a file in the user's home directory if an option is empty
constexpr const char* NoFile = "/dev/null/none";

using OptionsHolder = std::unique_ptr<PQconninfoOption, decltype(&PQconninfoFree)>;

//! Determines if the connection may use values of the process
/** @param host_values set to false if the connection must not take any value from the process

    @return 0 for OK, -1 if an exception was raised
*/
static inline int check_chooser(const Datasource* ds, bool& host_values, ExceptionSink* xsink) {
    host_values = false;
#if defined(_QORE_HAS_DATASOURCE_CONNECT_CHOOSERS) && defined(_QORE_HAS_DATASOURCE_CHOOSER_CALLER_DOMAINS)
    QoreDatasourceConnectChoosers choosers;
    if (ds->getConnectChoosers(choosers, xsink)) {
        return -1;
    }
    // libpq reads the environment and files
    QoreParseOptions restricting(PO_NO_EXTERNAL_INFO);
    restricting |= QoreParseOptions(PO_NO_FILESYSTEM);
    size_t num = choosers.size();
    for (size_t i = 0; i < num; ++i) {
        // a record that cannot be read is never a permission
        QoreModuleCommandRestrictions r;
        QoreParseOptions caller;
        if (!choosers.getRestrictions(i, r) || r.isSandboxed() || r.hasAny(restricting)
            || !choosers.getCallerDomainRestrictions(i, caller) || caller.hasAny(restricting)
            || !choosers.allowsUncontrolledApis(i)) {
            return 0;
        }
    }
    // a datasource always has a creator
    host_values = num > 0;
#elif defined(QORE_HAVE_CALLER_AMBIENT_PREDICATES)
    // a Qore library without the record: the code that opens the connection decides
    host_values = qore_caller_may_receive_host_secrets();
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
        xsink->raiseException("DBI:PGSQL:OPTION-ERROR", "the connection has no '%s' value, which must be given: the "
            "code that configured the connection cannot use the defaults of the process", opt);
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
/** @return 0 for OK, -1 if an exception was raised
*/
static inline int close_conninfo(QoreString& conninfo, ExceptionSink* xsink) {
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
    for (const PQconninfoOption* p = options.get(); p->keyword; ++p) {
        if (p->val) {
            continue;
        }
        // no value has a character that must be escaped, except possibly a compiled-in one
        if (const char* value = get_value(*p)) {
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
