/* -*- indent-tabs-mode: nil -*- */
/*
    QorePGConnection.cpp

    Qore Programming Language

    Copyright 2003 - 2026 Qore Technologies, s.r.o.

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

#include "pgsql.h"

#include "QorePGConnection.h"

#if defined(QDBI_METHOD_SELECT_COLUMNAR) || defined(QDBI_METHOD_STMT_FETCH_COLUMNAR)
#include <qore/QoreColumnarResult.h>
#endif

#if (defined _WIN32 || defined __WIN32__) && ! defined __CYGWIN__
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <poll.h>
#include <pwd.h>
#endif

#include <string.h>
#include <stdlib.h>
#include <cerrno>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <climits>
#include <cmath>
#include <limits>
#include <ctype.h>

#include <memory>
#include <typeinfo>
#include <unordered_set>
#include <vector>

// Qore's native bulk-load DBI contract was added after the mutation-observer stream API.  Treat the
// new method codes as an equivalent feature probe so build-tree headers with a stale generated
// qore-version.h still compile the required stream reporting.
#if defined(QORE_HAVE_SQL_MUTATION_OBSERVER) || defined(QDBI_METHOD_BULK_LOAD_BEGIN)
#define QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER 1
#endif

// postgresql uses an epoch starting at 2000-01-01, which is
// 10,957 days after the UNIX and Qore epoch of 1970-01-01
// there are 86,400 seconds in the average day (w/o DST changes)
#define PGSQL_EPOCH_OFFSET (10957 * 86400)

static char* qpg_copy_string_buffer(const QoreString* str) {
    size_t len = str->size();
    char* rv = (char*)malloc(len + 1);
    memcpy(rv, str->c_str(), len);
    rv[len] = '\0';
    return rv;
}

//------------------------------------------------------------------------------
// QorePGCancelHelper implementation
//------------------------------------------------------------------------------

QorePGCancelHelper::QorePGCancelHelper(PGconn* conn)
    : conn(conn), cancel_obj(nullptr) {
    if (smh && conn) {
        // Get a cancel object that can be used from another thread
        PGcancel* co = PQgetCancel(conn);
        cancel_obj.store(co, std::memory_order_release);
        if (co) {
            // Register cancel callback
            smh->registerCancelCallback(this, [this]() -> bool {
                // Load pointer atomically - it may be set to nullptr by destructor
                PGcancel* co = this->cancel_obj.load(std::memory_order_acquire);
                if (co) {
                    char errbuf[256];
                    int result = PQcancel(co, errbuf, sizeof(errbuf));
                    return result != 0;
                }
                return false;
            });
        }
    }
}

QorePGCancelHelper::~QorePGCancelHelper() {
    // Get the cancel object and set to nullptr atomically before unregistering
    // to prevent use-after-free if a callback is currently being invoked
    PGcancel* co = cancel_obj.exchange(nullptr, std::memory_order_acq_rel);
    if (smh && co) {
        // Unregister the callback
        smh->unregisterCancelCallback(this);
    }
    if (co) {
        PQfreeCancel(co);
    }
}

#ifdef _QORE_HAS_CANCELLABLE_POLL
using PgsqlConnectHolder = std::unique_ptr<PGconn, decltype(&PQfinish)>;

#ifdef HAVE_PQCONNINFO
// PQconnectPoll() has no public operation to advance past a timed-out server. Keep libpq in charge of
// ordinary failures, authentication and target_session_attrs; after a timeout, restart with only that
// host entry removed. In particular, never retry an authentication failure on another server.
class PgsqlConnectTargets {
public:
    explicit PgsqlConnectTargets(PGconn* pc) : options(PQconninfo(pc), PQconninfoFree) {
    }

    bool init(ExceptionSink* xsink) {
        if (!options) {
            xsink->raiseException("DBI:PGSQL:ERROR", "could not allocate PostgreSQL connection options");
            return false;
        }
        for (const PQconninfoOption* p = options.get(); p->keyword; ++p) {
            if ((p - options.get()) % 100 == 0 && qore_check_cancel(xsink)) {
                return false;
            }
            if (!strcmp(p->keyword, "host")) {
                if (!split(p->val, hosts, xsink)) {
                    return false;
                }
            } else if (!strcmp(p->keyword, "hostaddr")) {
                if (!split(p->val, addresses, xsink)) {
                    return false;
                }
            } else if (!strcmp(p->keyword, "port")) {
                if (!split(p->val, ports, xsink)) {
                    return false;
                }
                // An empty list element selects libpq's compiled-in port, not PGPORT. PQport()
                // returns that expanded value, so normalize before matching the active entry.
                assert(p->compiled);
                default_port = p->compiled;
                for (size_t i = 0; i < ports.size(); ++i) {
                    if (i % 100 == 0 && qore_check_cancel(xsink)) {
                        return false;
                    }
                    if (ports[i].empty()) {
                        ports[i] = p->compiled;
                    }
                }
            }
        }
        size_t count = std::max(hosts.size(), addresses.size());
        // PQconnectStart already validated the list lengths. Empty host/hostaddr and a single port
        // apply to every entry, including defaults supplied through PGSERVICE or the environment.
        hosts.resize(count);
        addresses.resize(count);
        if (ports.size() == 1) {
            ports.resize(count, ports.front());
        }
        assert(count && ports.size() == count);
        return true;
    }

    PGconn* next(PGconn* pc, ExceptionSink* xsink) {
        const char* host = PQhost(pc);
        const char* port = PQport(pc);
        // Older libpq versions return the original empty port instead of its default.
        if (!*port) {
            port = default_port.c_str();
        }
#ifdef HAVE_PQHOSTADDR
        const char* address = PQhostaddr(pc);
#endif
        size_t match = hosts.size();
        size_t default_match = hosts.size();
        for (size_t i = 0; i < hosts.size(); ++i) {
            if (i % 100 == 0 && qore_check_cancel(xsink)) {
                return nullptr;
            }
            const std::string& expected_host = hosts[i].empty() ? addresses[i] : hosts[i];
            if ((!expected_host.empty() && expected_host != host) || ports[i] != port) {
                continue;
            }
#ifdef HAVE_PQHOSTADDR
            if (!addresses[i].empty() && !sameAddress(addresses[i], address)) {
                continue;
            }
#endif
            if (expected_host.empty()) {
                default_match = i;
                continue;
            }
            match = i;
            break;
        }
        // PQhost() expands an empty host to libpq's compiled-in socket directory. Prefer an exact
        // match so that an earlier default socket that refused does not hide the active TCP host.
        if (match == hosts.size()) {
            match = default_match;
        }
        if (match != hosts.size()) {
            hosts.erase(hosts.begin() + match);
            addresses.erase(addresses.begin() + match);
            ports.erase(ports.begin() + match);
            if (hosts.empty()) {
                return nullptr;
            }
            QoreString conninfo;
            std::string host_list, address_list, port_list;
            if (!join(hosts, host_list, xsink) || !join(addresses, address_list, xsink)
                || !join(ports, port_list, xsink)) {
                return nullptr;
            }
            // the options have every value that the first attempt was given, also the empty ones, so nothing is
            // completed from the process here if it was not completed there
            for (const PQconninfoOption* p = options.get(); p->keyword; ++p) {
                if ((p - options.get()) % 100 == 0 && qore_check_cancel(xsink)) {
                    return nullptr;
                }
                const char* value = p->val;
                if (!strcmp(p->keyword, "host")) {
                    value = host_list.c_str();
                } else if (!strcmp(p->keyword, "hostaddr")) {
                    value = address_list.c_str();
                } else if (!strcmp(p->keyword, "port")) {
                    value = port_list.c_str();
                }
                if (value && !append(conninfo, p->keyword, value, xsink)) {
                    return nullptr;
                }
            }
            if (qore_check_cancel(xsink)) {
                return nullptr;
            }
            PGconn* next = PQconnectStart(conninfo.c_str());
            if (!next) {
                xsink->raiseException("DBI:PGSQL:ERROR", "the PostgreSQL client library could not allocate a connection");
            }
            return next;
        }
        // Never retry an unidentified entry, which could repeat a timeout forever.
        return nullptr;
    }

private:
    std::unique_ptr<PQconninfoOption, decltype(&PQconninfoFree)> options;
    std::vector<std::string> hosts, addresses, ports;
    std::string default_port;

    static bool split(const char* value, std::vector<std::string>& result, ExceptionSink* xsink) {
        const char* start = value ? value : "";
        const char* end;
        while ((end = strchr(start, ','))) {
            if (result.size() % 100 == 0 && qore_check_cancel(xsink)) {
                return false;
            }
            result.emplace_back(start, end - start);
            start = end + 1;
        }
        result.emplace_back(start);
        return true;
    }

    static bool join(const std::vector<std::string>& values, std::string& result, ExceptionSink* xsink) {
        for (size_t i = 0; i < values.size(); ++i) {
            if (i % 100 == 0 && qore_check_cancel(xsink)) {
                return false;
            }
            if (i) {
                result += ',';
            }
            result += values[i];
        }
        return true;
    }

    static bool append(QoreString& out, const char* keyword, const char* value, ExceptionSink* xsink) {
        out.sprintf(" %s='", keyword);
        for (const char* p = value; *p; ++p) {
            if ((p - value) % 100 == 0 && qore_check_cancel(xsink)) {
                return false;
            }
            if (*p == '\\' || *p == '\'') {
                out.concat('\\');
            }
            out.concat(*p);
        }
        out.concat('\'');
        return true;
    }

#ifdef HAVE_PQHOSTADDR
    static bool sameAddress(const std::string& expected, const char* actual) {
        if (expected == actual) {
            return true;
        }
        // PQhostaddr normalizes numeric addresses; an expanded IPv6 literal must still match.
        unsigned char left[16], right[16];
        for (int family : {AF_INET, AF_INET6}) {
            if (inet_pton(family, expected.c_str(), left) == 1 && inet_pton(family, actual, right) == 1) {
                return !memcmp(left, right, family == AF_INET ? 4 : 16);
            }
        }
        return false;
    }
#endif
};
#endif

static std::string pgsql_connect_endpoint(PGconn* pc) {
    std::string endpoint = PQhost(pc);
    endpoint += '\n';
    endpoint += PQport(pc);
#ifdef HAVE_PQHOSTADDR
    endpoint += '\n';
    endpoint += PQhostaddr(pc);
#endif
    return endpoint;
}

// connects to the server with PQconnectStart() and PQconnectPoll(), waiting on the connection's socket with
// qore_cancellable_poll(), so that a cancelled thread or an interrupted program ends a connection attempt as soon as
// it is requested; PQconnectdb() blocks until the server answers or the connection attempt times out, which can be
// never. libpq does not apply connect_timeout to a connection made this way, so the timeout is applied here
// separately to each selected endpoint; a timed-out host is removed before trying the remaining list.
// Returns nullptr only if an exception was raised; otherwise the caller
// checks the status of the connection returned
static PGconn* pgsql_connect_cancellable(const char* conninfo, int connect_timeout_s, ExceptionSink* xsink) {
    if (qore_check_cancel(xsink)) {
        return nullptr;
    }
    PgsqlConnectHolder holder(PQconnectStart(conninfo), PQfinish);
    if (!holder) {
        xsink->raiseException("DBI:PGSQL:ERROR", "the PostgreSQL client library could not allocate a connection");
        return nullptr;
    }
    PGconn* pc = holder.get();
    // There is no PGresult for a startup failure. Ask libpq for the SQLSTATE alongside the
    // diagnostic while connecting, then restore its default for queries.
    PQsetErrorVerbosity(pc, PQERRORS_VERBOSE);
    if (PQstatus(pc) == CONNECTION_BAD) {
        return holder.release();
    }
#ifdef HAVE_PQCONNINFO
    std::unique_ptr<PgsqlConnectTargets> targets;
#endif
    std::string endpoint = pgsql_connect_endpoint(pc);
    // the absolute deadline in ms (monotonic), or -1 for no timeout
    int64 deadline = connect_timeout_s > 0
        ? q_clock_getmicros_monotonic() / 1000 + static_cast<int64>(connect_timeout_s) * 1000 : -1;
    // the first wait is for the socket to become writable, as with PQconnectPoll() after PQconnectStart()
    PostgresPollingStatusType st = PGRES_POLLING_WRITING;
    while (PQstatus(pc) != CONNECTION_BAD && st != PGRES_POLLING_OK && st != PGRES_POLLING_FAILED) {
        if (qore_check_cancel(xsink)) {
            return nullptr;
        }
        std::string current_endpoint = pgsql_connect_endpoint(pc);
        if (current_endpoint != endpoint) {
            endpoint = std::move(current_endpoint);
            deadline = connect_timeout_s > 0
                ? q_clock_getmicros_monotonic() / 1000 + static_cast<int64>(connect_timeout_s) * 1000 : -1;
        }
        int timeout_ms = -1;
        if (deadline >= 0) {
            int64 remaining = deadline - q_clock_getmicros_monotonic() / 1000;
            if (remaining <= 0) {
#ifdef HAVE_PQCONNINFO
                if (!targets) {
                    targets.reset(new PgsqlConnectTargets(pc));
                    if (!targets->init(xsink)) {
                        return nullptr;
                    }
                }
                PgsqlConnectHolder next(targets->next(pc, xsink), PQfinish);
                if (*xsink) {
                    return nullptr;
                }
                if (next) {
                    holder = std::move(next);
                    pc = holder.get();
                    PQsetErrorVerbosity(pc, PQERRORS_VERBOSE);
                    if (PQstatus(pc) == CONNECTION_BAD) {
                        return holder.release();
                    }
                    endpoint = pgsql_connect_endpoint(pc);
                    deadline = q_clock_getmicros_monotonic() / 1000
                        + static_cast<int64>(connect_timeout_s) * 1000;
                    st = PGRES_POLLING_WRITING;
                    continue;
                }
#endif
                xsink->raiseException("DBI:PGSQL:ERROR", "timeout expired");
                return nullptr;
            }
            timeout_ms = remaining > INT_MAX ? INT_MAX : static_cast<int>(remaining);
        }
        struct pollfd pfd;
        pfd.fd = PQsocket(pc);
        pfd.events = st == PGRES_POLLING_READING ? POLLIN : POLLOUT;
        pfd.revents = 0;
        int rc = qore_cancellable_poll(&pfd, 1, timeout_ms, xsink, "connecting to the PostgreSQL server");
        if (rc == QORE_POLL_CANCELLED) {
            return nullptr;
        }
        if (rc < 0) {
            int err = errno;
            xsink->raiseErrnoException("DBI:PGSQL:ERROR", err, "error waiting for the connection to the PostgreSQL "
                "server");
            return nullptr;
        }
        if (!rc) {
            // the timeout expired; checked at the top of the loop
            continue;
        }
        st = PQconnectPoll(pc);
    }
    PQsetErrorVerbosity(pc, PQERRORS_DEFAULT);
    return holder.release();
}
#else
// with an older Qore library without a cancellable wait, the connection is checked for a cancellation before it is
// made, and the connection attempt cannot be interrupted
static PGconn* pgsql_connect_cancellable(const char* conninfo, int connect_timeout_s, ExceptionSink* xsink) {
    if (qore_check_cancel(xsink)) {
        return nullptr;
    }
    return PQconnectdb(conninfo);
}
#endif

//------------------------------------------------------------------------------
// QorePGTimeZoneSpec implementation
//------------------------------------------------------------------------------

// the longest region name accepted; IANA names are far shorter
#define QPG_MAX_TZ_REGION_LEN 255

//! Returns true if the only exception in \a xsink is the server's refusal of a session time zone
static bool qpg_is_timezone_error(ExceptionSink* xsink) {
    QoreStringValueHelper err(xsink->getExceptionErr());
    return !strcmp(err->c_str(), "DBI:PGSQL:TIMEZONE-ERROR");
}

static void qpg_tz_error(ExceptionSink* xsink, const char* value, const char* reason) {
    xsink->raiseException("DBI:PGSQL:TIMEZONE-ERROR", "invalid \"timezone\" option value '%s': %s; expecting a time "
        "zone region name (ex: \"Europe/Prague\") or a UTC offset in whole minutes (ex: \"+01:00\" or \"-05:30\")",
        value, reason);
}

int QorePGTimeZoneSpec::parse(const char* value, ExceptionSink* xsink) {
    assert(value);
    name = value;
    if (*value == '+' || *value == '-') {
        return parseOffset(value, xsink);
    }
    return parseRegion(value, xsink);
}

int QorePGTimeZoneSpec::parseOffset(const char* value, ExceptionSink* xsink) {
    // [+-]HH[[:]MM[[:]SS]]: the format accepted by Qore for UTC offsets
    int parts[3] = {0, 0, 0};
    int count = 0;
    const char* p = value + 1;
    while (true) {
        if (!isdigit(static_cast<unsigned char>(p[0])) || !isdigit(static_cast<unsigned char>(p[1]))) {
            qpg_tz_error(xsink, value, "each part of a UTC offset must have exactly two digits");
            return -1;
        }
        parts[count++] = (p[0] - '0') * 10 + (p[1] - '0');
        p += 2;
        if (!*p) {
            break;
        }
        if (count == 3) {
            qpg_tz_error(xsink, value, "excess text after the seconds of the UTC offset");
            return -1;
        }
        if (*p == ':') {
            ++p;
        }
    }
    if (parts[1] > 59 || parts[2] > 59) {
        qpg_tz_error(xsink, value, "the minutes and seconds of a UTC offset must be less than 60");
        return -1;
    }
    if (parts[2]) {
        qpg_tz_error(xsink, value, "PostgreSQL supports UTC offsets in whole minutes only");
        return -1;
    }
    is_offset = true;
    offset_minutes = parts[0] * 60 + parts[1];
    if (*value == '-') {
        offset_minutes = -offset_minutes;
    }
    // nullptr (UTC) for a zero offset
    zone = findCreateOffsetZone(offset_minutes * 60);
    return 0;
}

int QorePGTimeZoneSpec::parseRegion(const char* value, ExceptionSink* xsink) {
    // IANA region names: letters, digits, '/', '_', '-' and '+', starting with a letter, with no empty
    // component; this also excludes file paths, which Qore would load but PostgreSQL does not accept
    size_t len = strlen(value);
    if (!len) {
        qpg_tz_error(xsink, value, "the value is empty");
        return -1;
    }
    if (len > QPG_MAX_TZ_REGION_LEN) {
        qpg_tz_error(xsink, value, "the region name is too long");
        return -1;
    }
    if (!isalpha(static_cast<unsigned char>(*value))) {
        qpg_tz_error(xsink, value, "a region name must start with a letter");
        return -1;
    }
    for (const char* p = value; *p; ++p) {
        unsigned char c = static_cast<unsigned char>(*p);
        if (c == '/') {
            if (p[1] == '/' || !p[1]) {
                qpg_tz_error(xsink, value, "a region name cannot have an empty component");
                return -1;
            }
            continue;
        }
        if (!isalnum(c) && c != '_' && c != '-' && c != '+') {
            qpg_tz_error(xsink, value, "a region name may only contain letters, digits, '/', '_', '-' and '+'");
            return -1;
        }
    }
    ExceptionSink lookup_xsink;
    const AbstractQoreZoneInfo* tz = find_create_timezone(value, &lookup_xsink);
    if (lookup_xsink) {
        lookup_xsink.clear();
        qpg_tz_error(xsink, value, "the region is unknown on the client (no zoneinfo data could be loaded for it)");
        return -1;
    }
    is_offset = false;
    region = value;
    zone = tz;
    return 0;
}

int QorePGTimeZoneSpec::setFromZone(const AbstractQoreZoneInfo* tz) {
    const char* rn = tz_get_region_name(tz);
    std::string region = rn && *rn ? rn : "UTC";
    // a zone loaded from a file is named by its path: its region is the path below the zoneinfo directory
    if (region[0] == '/') {
#ifdef _WIN32
        return -1;
#else
        char path[PATH_MAX];
        if (!realpath(region.c_str(), path)) {
            return -1;
        }
        const char* p = strstr(path, "/zoneinfo/");
        if (!p) {
            return -1;
        }
        region = p + strlen("/zoneinfo/");
#endif
    }
    ExceptionSink xsink;
    if (parseRegion(region.c_str(), &xsink)) {
        xsink.clear();
        return -1;
    }
    name = region;
    // the driver converts date/time values in the Program's zone itself
    zone = tz;
    return 0;
}

int QorePGTimeZoneSpec::getSql(const QorePGConnection& conn, PGconn* pc, std::string& sql,
        ExceptionSink* xsink) const {
    if (is_offset) {
        // a quoted offset is a POSIX zone, where the sign is inverted (positive is west of UTC); an INTERVAL is
        // an offset east of UTC as in Qore
        int abs_minutes = offset_minutes < 0 ? -offset_minutes : offset_minutes;
        QoreStringMaker str("SET TIME ZONE INTERVAL '%c%02d:%02d' HOUR TO MINUTE", offset_minutes < 0 ? '-' : '+',
            abs_minutes / 60, abs_minutes % 60);
        sql = str.c_str();
        return 0;
    }
    std::unique_ptr<char, decltype(&PQfreemem)> literal(PQescapeLiteral(pc, region.c_str(), region.size()),
        PQfreemem);
    if (!literal) {
        xsink->raiseException("DBI:PGSQL:TIMEZONE-ERROR", "cannot quote time zone region '%s': %s", region.c_str(),
            conn.redacted(PQerrorMessage(pc)).c_str());
        return -1;
    }
    sql = "SET TIME ZONE ";
    sql += literal.get();
    return 0;
}

// declare static members
qore_pg_data_map_t QorePgsqlStatement::data_map;
qore_pg_array_data_map_t QorePgsqlStatement::array_data_map;
qore_pg_array_type_map_t QorePgsqlStatement::array_type_map;

#ifdef DEBUG
void do_output(char* p, unsigned len) {
    for (unsigned i = 0; i < len; ++i)
        printd(0, "do_output: %2d: %02x\n", i, (int)p[i]);
}
#endif

void qore_pg_numeric::convertToHost() {
    ndigits = ntohs(ndigits);
    weight = ntohs(weight);
    sign = ntohs(sign);
    dscale = ntohs(dscale);

#ifdef DEBUG_1
    printd(0, "qpg_data_numeric::convertToHost() ndigits: %hd weight: %hd sign: %hd dscale: %hd\n", ndigits, weight, sign, dscale);
    for (unsigned i = 0; i < ndigits; ++i)
        printd(0, " + %hu\n", ntohs(digits[i]));
#endif
}

QoreValue qore_pg_numeric::toOptimal() const {
    QoreString str;
    toStr(str);

    // an integer is returned only if a 64-bit integer can hold the value exactly; any other value is a number, so
    // that a value is never clamped to the integer range
    if (isInt64(str)) {
        return str.toBigInt();
    }

    return new QoreNumberNode(str.c_str());
}

bool qore_pg_numeric::isInt64(const QoreString& str) const {
    unsigned short s = static_cast<unsigned short>(sign);
    // NaN and the infinities are not integers
    if (s != PGSQL_NUMERIC_POS && s != PGSQL_NUMERIC_NEG) {
        return false;
    }
    // the value is sum(digits[i] * 10000^(weight - i)): an integer has no nonzero digit group after the decimal
    // point (the server does not send trailing zero groups, but they would not make a fraction)
    for (int d = weight + 1 < 0 ? 0 : weight + 1; d < ndigits; ++d) {
        if (digits[d]) {
            return false;
        }
    }
    // zero (no nonzero digit group), or a value below 10000^4 = 10^16: always fits
    if (weight < 4) {
        return true;
    }
    // 10000^5 = 10^20 or more: never fits
    if (weight > 4) {
        return false;
    }
    // 10^16 <= |value| < 10^20: compare the integer digits with the bound for the sign, by length and then
    // lexically (neither has leading zeros)
    static const char max_pos[] = "9223372036854775807";
    static const char max_neg[] = "9223372036854775808";
    bool neg = s == PGSQL_NUMERIC_NEG;
    const char* p = str.c_str() + (neg ? 1 : 0);
    size_t len = strcspn(p, ".");
    const size_t bound_len = sizeof(max_pos) - 1;
    if (len != bound_len) {
        return len < bound_len;
    }
    return strncmp(p, neg ? max_neg : max_pos, bound_len) <= 0;
}

QoreStringNode* qore_pg_numeric::toString() const {
    QoreStringNode* str = new QoreStringNode;
    toStr(*str);
    return str;
}

QoreNumberNode* qore_pg_numeric::toNumber() const {
    QoreString str;
    toStr(str);

    return new QoreNumberNode(str.c_str());
}

void qore_pg_numeric::toStr(QoreString& str) const {
    // the special values have no digits
    switch (static_cast<unsigned short>(sign)) {
        case PGSQL_NUMERIC_NAN:
            str.concat("NaN");
            return;
        case PGSQL_NUMERIC_PINF:
            str.concat("Infinity");
            return;
        case PGSQL_NUMERIC_NINF:
            str.concat("-Infinity");
            return;
        case PGSQL_NUMERIC_NEG:
            str.concat('-');
            break;
        default:
            break;
    }

    //printd(5, "qore_pg_numeric::toStr() ndigits: %d weight: %d dscale: %d\n", ndigits, weight, dscale);

    // the digits before the decimal point; the value is sum(digits[i] * 10000^(weight - i)), so digit group i is
    // the (weight - i)th power of 10000, and groups the server did not send (trailing zero groups) are 0
    int d;
    if (weight < 0) {
        d = weight + 1;
        str.concat('0');
    } else {
        for (d = 0; d <= weight; ++d) {
            unsigned dig = d < ndigits ? ntohs(digits[d]) : 0;
            // the first group has no leading zeros
            str.sprintf(d ? "%04u" : "%u", dig);
        }
    }

    // the display scale gives the number of digits after the decimal point: whole groups are written, then the
    // string is cut to the display scale
    if (dscale > 0) {
        str.concat('.');
        size_t end = str.size() + dscale;
        for (int i = 0; i < dscale; ++d, i += 4) {
            unsigned dig = (d >= 0 && d < ndigits) ? ntohs(digits[d]) : 0;
            str.sprintf("%04u", dig);
        }
        str.terminate(end);
    }

    //printd(5, "qore_pg_numeric::toStr() str: '%s'\n", str.c_str());
}

size_t qore_pg_numeric::rawSize() const {
    return sizeof(qore_pg_numeric_base) + sizeof(short) * ntohs(ndigits);
}

qore_pg_numeric_out::qore_pg_numeric_out(const QoreNumberNode* n) {
    // NaN and the infinities have no digits; the server's binary numeric format has a sign for each (servers before
    // PostgreSQL 14 reject the infinities)
    if (n->nan() || n->inf()) {
        unsigned short special = n->nan() ? PGSQL_NUMERIC_NAN
            : (n->sign() < 0 ? PGSQL_NUMERIC_NINF : PGSQL_NUMERIC_PINF);
        sign = static_cast<short>(special);
        convertToNet();
        return;
    }

    QoreString str;
    n->getStringRepresentation(str);

    //printd(5, "qore_pg_numeric_out::qore_pg_numeric_out() this %p str: '%s'\n", this, str.c_str());

    // populate structure
    int nsign = n->sign();
    if (nsign < 0) {
        // this is what the server sends for negative numbers
        sign = PGSQL_NUMERIC_NEG;
        // remove the minus sign from the string
        str.trim_leading('-');
    }
    qore_offset_t di = str.find('.');
    if (di == -1)
        di = str.strlen();

    //printd(5, "find: '%s' di: %lld\n", str.c_str(), di);

    // reserve the exact number of base-10000 digits the value needs: one per four decimal
    // digits on each side of the decimal point, rounded up
    digits.reserve(((di + 3) / 4) + ((str.size() - di + 3) / 4));

    char buf[5];
    int i = 0;
    if (di != 1 || str[0] != '0') {
        while (i < di) {
            // get the remaining number of digits up to the decimal place
            int nd = (di - i) % 4;
            if (!nd)
                nd = 4;
            for (int j = 0; j < nd; ++j)
                buf[j] = (str.c_str() + i)[j];
            buf[nd] = '\0';
            if (!addDigit(atoi(buf))) {
                break;
            }
            if (ndigits > 1)
                ++weight;
            //printd(5, "adding digits: '%s' (%d)\n", buf, atoi(buf));
            i += nd;
        }
    } else {
        weight = -1;
        i = 1;
    }

    // now add digits after the decimal point
    if (i != (int)str.size()) {
        // skip decimal point
        ++i;
        di = str.size();
        // the display scale is the total number of digits after the decimal point; the server
        // cannot represent more than PGSQL_MAX_DSCALE of them, so the rest are dropped, which
        // is what the server itself does with a value that overflows the column's scale
        qore_offset_t frac = di - i;
        if (frac > PGSQL_MAX_DSCALE) {
            frac = PGSQL_MAX_DSCALE;
            di = i + frac;
        }
        dscale = (short)frac;
        while (i < di) {
            int nd = di - i;
            if (nd > 4)
                nd = 4;
            for (int j = 0; j < nd; ++j)
                buf[j] = (str.c_str() + i)[j];
            while (nd < 4)
                buf[nd++] = '0';
            buf[nd] = '\0';
            if (!addDigit(atoi(buf))) {
                break;
            }
            //printd(5, "adding (after decimal point) digits: '%s' (%d)\n", buf, atoi(buf));
            i += 4;
        }
    } else {
        // trim off trailing zeros when there are no digits after the decimal point
        while (ndigits && !digits[ndigits - 1]) {
            --ndigits;
            digits.pop_back();
        }
    }

    convertToNet();
}

bool qore_pg_numeric_out::addDigit(unsigned short digit) {
    // ndigits is a signed 16-bit field on the wire, so a value needing more digits than that
    // cannot be sent at all; stop rather than wrap the count into a negative number
    if (ndigits == PGSQL_MAX_NDIGITS) {
        return false;
    }
    digits.push_back(digit);
    ++ndigits;
    return true;
}

void qore_pg_numeric_out::convertToNet() {
    assert(ndigits >= 0 && (size_t)ndigits <= digits.size());

    printd(5, "qore_pg_numeric_out::convertToNet() ndigits: %hd weight: %hd sign: %hd dscale: %hd\n",
        ndigits, weight, sign, dscale);

    buf.reserve(4 + ndigits);
    buf.push_back(htons(ndigits));
    buf.push_back(htons(weight));
    buf.push_back(htons(sign));
    buf.push_back(htons(dscale));
    for (unsigned i = 0; i < (unsigned)ndigits; ++i) {
        //printd(5, " + %hu\n", digits[i]);
        buf.push_back(htons(digits[i]));
    }

    //do_output(getData(), getSize());
}

// bind functions
static QoreValue qpg_data_bool(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    return *((bool*)data);
}

static QoreValue qpg_data_bytea(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    void* dc = malloc(len);
    memcpy(dc, data, len);
    return new BinaryNode(dc, len);
}

static QoreValue qpg_data_char(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    QoreStringNode* rv = new QoreStringNode(data, len);
    rv->trim_trailing();
    return rv;
}

static QoreValue qpg_data_int8(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    return MSBi8(*((uint64_t *)data));
}

static QoreValue qpg_data_int4(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    // Cast to signed to handle negative values correctly
    return (int32_t)ntohl(*((uint32_t *)data));
}

static QoreValue qpg_data_int2(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    // Cast to signed to handle negative values correctly
    return (int16_t)ntohs(*((uint16_t *)data));
}

static QoreValue qpg_data_text(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    return new QoreStringNode((char*)data, len, enc);
}

static QoreValue qpg_data_jsonb(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    // skip initial 0x01 byte at the beginning of JSONB data returned
    if (data[0] == 1) {
        ++data;
        --len;
    }
    return new QoreStringNode((char*)data, len, enc);
}

static QoreValue qpg_data_float4(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    float fv = MSBf4(*((float *)data));
    return (double)fv;
}

static QoreValue qpg_data_float8(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    double fv = MSBf8(*((double *)data));
    return fv;
}

#if defined(QDBI_METHOD_SELECT_COLUMNAR) || defined(QDBI_METHOD_STMT_FETCH_COLUMNAR)
static int64_t qpg_read_int8(const char* data) {
    uint64_t raw;
    memcpy(&raw, data, sizeof(raw));
    return MSBi8(raw);
}

static int32_t qpg_read_int4(const char* data) {
    uint32_t raw;
    memcpy(&raw, data, sizeof(raw));
    return static_cast<int32_t>(ntohl(raw));
}

static int16_t qpg_read_int2(const char* data) {
    uint16_t raw;
    memcpy(&raw, data, sizeof(raw));
    return static_cast<int16_t>(ntohs(raw));
}

static float qpg_read_float4(const char* data) {
    float raw;
    memcpy(&raw, data, sizeof(raw));
    return MSBf4(raw);
}

static double qpg_read_float8(const char* data) {
    double raw;
    memcpy(&raw, data, sizeof(raw));
    return MSBf8(raw);
}

static bool qpg_get_columnar_buffer_type(Oid oid, QoreBufferElementType& buffer_type,
        QoreColumnarColumnType& column_type) {
    switch (oid) {
        case BOOLOID:
            buffer_type = QoreBufferElementType::Bool;
            column_type = QoreColumnarColumnType::Bool;
            return true;
        case INT2OID:
            buffer_type = QoreBufferElementType::Int16;
            column_type = QoreColumnarColumnType::Int;
            return true;
        case INT4OID:
        case OIDOID:
        case XIDOID:
        case CIDOID:
            buffer_type = QoreBufferElementType::Int32;
            column_type = QoreColumnarColumnType::Int;
            return true;
        case INT8OID:
            buffer_type = QoreBufferElementType::Int64;
            column_type = QoreColumnarColumnType::Int;
            return true;
        case FLOAT4OID:
            buffer_type = QoreBufferElementType::Float32;
            column_type = QoreColumnarColumnType::Float;
            return true;
        case FLOAT8OID:
            buffer_type = QoreBufferElementType::Float64;
            column_type = QoreColumnarColumnType::Float;
            return true;
        case CHAROID:
        case BPCHAROID:
        case TEXTOID:
        case VARCHAROID:
        case NAMEOID:
        case UNKNOWNOID:
        case XMLOID:
        case JSONOID:
        case JSONBOID:
        case UUIDOID:
            buffer_type = QoreBufferElementType::String;
            column_type = QoreColumnarColumnType::String;
            return true;
        default:
            return false;
    }
}

static QoreColumnarColumnType qpg_get_columnar_column_type(Oid oid, QorePGConnection* conn) {
    switch (oid) {
        case BOOLOID:
            return QoreColumnarColumnType::Bool;
        case INT2OID:
        case INT4OID:
        case INT8OID:
        case OIDOID:
        case XIDOID:
        case CIDOID:
            return QoreColumnarColumnType::Int;
        case FLOAT4OID:
        case FLOAT8OID:
            return QoreColumnarColumnType::Float;
        case NUMERICOID:
        case CASHOID:
            return QoreColumnarColumnType::Number;
        case BYTEAOID:
            return QoreColumnarColumnType::Binary;
        case ABSTIMEOID:
        case RELTIMEOID:
        case DATEOID:
        case TIMEOID:
        case TIMETZOID:
        case TIMESTAMPOID:
        case TIMESTAMPTZOID:
        case INTERVALOID:
        case TINTERVALOID:
            return QoreColumnarColumnType::Date;
        case CHAROID:
        case BPCHAROID:
        case TEXTOID:
        case VARCHAROID:
        case NAMEOID:
        case UNKNOWNOID:
        case XMLOID:
        case JSONOID:
        case JSONBOID:
        case UUIDOID:
            return QoreColumnarColumnType::String;
        default:
            if ((conn->getVectorOid() && oid == conn->getVectorOid())
                    || (conn->getHalfvecOid() && oid == conn->getHalfvecOid())
                    || (conn->getSparsevecOid() && oid == conn->getSparsevecOid())) {
                return QoreColumnarColumnType::Auto;
            }
            return QoreColumnarColumnType::Auto;
    }
}

static bool qpg_get_numeric_typmod(int fmod, int32_t& precision, int32_t& scale) {
    if (fmod < 0) {
        return false;
    }

    int typmod = fmod - 4;
    if (typmod < 0) {
        return false;
    }

    precision = static_cast<int32_t>((typmod >> 16) & 0xffff);
    scale = static_cast<int32_t>(static_cast<int16_t>(typmod & 0xffff));
    return precision > 0 && scale >= 0 && scale <= precision;
}

static std::string qpg_get_columnar_native_type(Oid oid, int fmod, QorePGConnection* conn) {
    switch (oid) {
        case BOOLOID: return "boolean";
        case INT2OID: return "smallint";
        case INT4OID: return "integer";
        case INT8OID: return "bigint";
        case OIDOID: return "oid";
        case XIDOID: return "xid";
        case CIDOID: return "cid";
        case FLOAT4OID: return "real";
        case FLOAT8OID: return "double precision";
        case NUMERICOID: {
            int32_t precision = 0;
            int32_t scale = 0;
            if (qpg_get_numeric_typmod(fmod, precision, scale)) {
                return "numeric(" + std::to_string(precision) + "," + std::to_string(scale) + ")";
            }
            return "numeric";
        }
        case CASHOID: return "money";
        case BYTEAOID: return "bytea";
        case CHAROID: return "char";
        case BPCHAROID: return "bpchar";
        case TEXTOID: return "text";
        case VARCHAROID: return "varchar";
        case NAMEOID: return "name";
        case UNKNOWNOID: return "unknown";
        case XMLOID: return "xml";
        case JSONOID: return "json";
        case JSONBOID: return "jsonb";
        case UUIDOID: return "uuid";
        case DATEOID: return "date";
        case TIMEOID: return "time";
        case TIMETZOID: return "timetz";
        case TIMESTAMPOID: return "timestamp";
        case TIMESTAMPTZOID: return "timestamptz";
        case INTERVALOID: return "interval";
        case ABSTIMEOID: return "abstime";
        case RELTIMEOID: return "reltime";
        case TINTERVALOID: return "tinterval";
        default:
            if (conn->getVectorOid() && oid == conn->getVectorOid()) {
                return "vector";
            }
            if (conn->getHalfvecOid() && oid == conn->getHalfvecOid()) {
                return "halfvec";
            }
            if (conn->getSparsevecOid() && oid == conn->getSparsevecOid()) {
                return "sparsevec";
            }
            return std::string();
    }
}
#endif

static QoreValue qpg_data_abstime(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    int val = ntohl(*((uint32_t *)data));
    return DateTimeNode::makeAbsolute(conn->getTZ(), (int64)val, 0);
}

static QoreValue qpg_data_reltime(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    int val = ntohl(*((uint32_t *)data));
    return new DateTimeNode(0, 0, 0, 0, 0, val, 0, true);
}

static QoreValue qpg_data_timestamptz(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    if (conn->has_integer_datetimes()) {
        int64 val = MSBi8(*((uint64_t *)data));
        int64 secs = val / 1000000;
        int us = val % 1000000;
        secs += PGSQL_EPOCH_OFFSET;
        return DateTimeNode::makeAbsolute(conn->getTZ(), secs, us);
    }
    double fv = MSBf8(*((double *)data));
    int64 nv = (int64)fv;
    int us = (int)((fv - (double)nv) * 1000000.0);
    nv += PGSQL_EPOCH_OFFSET;
    return DateTimeNode::makeAbsolute(conn->getTZ(), nv, us);
}

static QoreValue qpg_data_timestamp(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    if (conn->has_integer_datetimes()) {
        int64 val = MSBi8(*((uint64_t *)data));

        // convert from u-secs to seconds and milliseconds
        int64 secs = val / 1000000;
        int us = val % 1000000;
        secs += PGSQL_EPOCH_OFFSET;
        return DateTimeNode::makeAbsoluteLocal(conn->getTZ(), secs, us);
    }
    double fv = MSBf8(*((double *)data));
    int64 nv = (int64)fv;
    int us = (int)((fv - (double)nv) * 1000000.0);
    nv += PGSQL_EPOCH_OFFSET;
    return DateTimeNode::makeAbsolute(conn->getTZ(), nv, us);
}

// the DATEOID format is a signed 32-bit integer giving the day offset from 2000-01-01
static QoreValue qpg_data_date(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    int32_t val = ntohl(*((int32_t*)data));
    int64 v = (static_cast<int64>(val) + 10957) * 86400;
    return new DateTimeNode(v);
}

static QoreValue qpg_data_interval(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    int64 secs;
    int hours;
    int minutes;

    qore_pg_interval *iv = (qore_pg_interval *)data;
    // create interval with microsecond resolution
    int64 us;
    if (conn->has_integer_datetimes()) {
        us = MSBi8(iv->time.i);
        secs = us / 1000000;
        us %= 1000000;
        //printd(5, "got interval %lld: secs: %lld us: %lld (day: %d)\n", MSBi8(iv->time.i), secs, us, conn->has_interval_day());
    } else {
        double f = MSBf8(iv->time.f);
        secs = (int64)f;
        us = (int)((f - (double)secs) * 1000000.0);
    }
    hours = secs / 3600;
    if (hours)
        secs -= hours * 3600;
    minutes = secs / 60;
    if (minutes)
        secs -= minutes* 60;
    if (conn->has_interval_day())
        return DateTimeNode::makeRelative(0, ntohl(iv->rest.with_day.month), ntohl(iv->rest.with_day.day), hours, minutes, secs, us);
    return DateTimeNode::makeRelative(0, ntohl(iv->rest.month), 0, hours, minutes, secs, us);
}

static QoreValue qpg_data_time(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    int64 secs;
    int us;
    if (conn->has_integer_datetimes()) {
        int64 val = MSBi8(*((uint64_t *)data));
        secs = val / 1000000;
        us = val % 1000000;
    } else {
        double val = MSBf8(*((double *)data));
        secs = (int64)val;
        us = (int)((val - (double)secs) * 1000000.0);
    }
    //printd(5, "qpg_data_time() %lld.%06d\n", secs, us);
    // create the date/time value from an offset in the current time zone
    return DateTimeNode::makeAbsoluteLocal(conn->getTZ(), secs, us);
}

static QoreValue qpg_data_timetz(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    qore_pg_time_tz_adt *tm = (qore_pg_time_tz_adt *)data;
    int64 secs;
    // postgresql gives the time zone in seconds west of UTC
    int zone = ntohl(tm->zone);

    int us;
    if (conn->has_integer_datetimes()) {
        int64 val = MSBi8(tm->time.i);
        secs = val / 1000000;
        us = val % 1000000;
    } else {
        double val = MSBf8(tm->time.f);
        secs = (int64)val;
        us = (int)((val - (double)secs) * 1000000.0);
    }
    //printd(5, "zone: %d secs: %lld.%06d\n", zone, secs, us);

    return DateTimeNode::makeAbsoluteLocal(findCreateOffsetZone(-zone), secs, us);
}

static QoreValue qpg_data_tinterval(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    //printd(5, "qpg_data_tinterval(row: %d, col: %d, type: %d) this: %p len: %d\n", row, col, type, this, len);
    TimeIntervalData *td = (TimeIntervalData*)data;

    int64 i = (int64)(int)ntohl(td->data[0]);
    DateTime dt(i);
    QoreStringNode* str = new QoreStringNode();
    str->sprintf("[\"%04d-%02d-%02d %02d:%02d:%02d\" ", dt.getYear(), dt.getMonth(), dt.getDay(), dt.getHour(), dt.getMinute(), dt.getSecond());
    dt.setDate((int64)ntohl(td->data[1]));
    str->sprintf("\"%04d-%02d-%02d %02d:%02d:%02d\"]", dt.getYear(), dt.getMonth(), dt.getDay(), dt.getHour(), dt.getMinute(), dt.getSecond());

    // NOTE: ignoring tinverval->status, it is assumed that any value here will be valid
    //printd(5, "status: %d s0: %d s1: %d\n", ntohl(td->status), s0, s1);

    return str;
}

static QoreValue qpg_data_numeric(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    // issue #4249: we cannot write directly to the data, as we may be called multiple times on the same data
    qore_pg_numeric* num = reinterpret_cast<qore_pg_numeric*>(data);
    size_t size = num->rawSize();
    qore_pg_numeric* nd = (qore_pg_numeric*)malloc(size);
    ON_BLOCK_EXIT(free, nd);
    memcpy(nd, num, size);

    nd->convertToHost();
    int nc = conn->getNumeric();
    if (nc == OPT_NUM_OPTIMAL)
        return nd->toOptimal();
    if (nc == OPT_NUM_NUMERIC)
        return nd->toNumber();
    assert(nc == OPT_NUM_STRING);
    return nd->toString();
}

// returns the decimal value of a money value: an int8 in the smallest unit of the session's currency
static QoreNumberNode* qpg_money_to_number(int64 v, int frac_digits) {
    // the magnitude as unsigned, so that the most negative value can be negated
    uint64_t m = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    char digits[32];
    int len = snprintf(digits, sizeof digits, "%llu", (unsigned long long)m);
    std::string str;
    if (v < 0) {
        str += '-';
    }
    if (len <= frac_digits) {
        str += "0.";
        str.append(frac_digits - len, '0');
        str += digits;
    } else {
        str.append(digits, len - frac_digits);
        if (frac_digits) {
            str += '.';
            str.append(digits + len - frac_digits);
        }
    }
    return new QoreNumberNode(str.c_str());
}

// converts a plain decimal string (an optional '-', digits and an optional '.' with digits) to the int8 value of
// money with the given number of fractional digits, rounding half away from zero as the server does; returns 0 for
// OK, -1 if the value is out of the range of money or not in this format
static int qpg_decimal_to_money(const char* str, int frac_digits, int64& rv) {
    const char* p = str;
    bool neg = false;
    if (*p == '-') {
        neg = true;
        ++p;
    }
    const uint64_t limit = neg ? (uint64_t)1 << 63 : ((uint64_t)1 << 63) - 1;
    uint64_t m = 0;
    auto add_digit = [&m, limit](int d) -> int {
        if (m > (limit - d) / 10) {
            return -1;
        }
        m = m * 10 + d;
        return 0;
    };
    if (!isdigit(*p)) {
        return -1;
    }
    for (; isdigit(*p); ++p) {
        if (add_digit(*p - '0')) {
            return -1;
        }
    }
    if (*p == '.') {
        ++p;
    }
    // the fractional digits that the currency has, then the next one to round
    for (int i = 0; i < frac_digits; ++i) {
        int d = 0;
        if (isdigit(*p)) {
            d = *p - '0';
            ++p;
        }
        if (add_digit(d)) {
            return -1;
        }
    }
    if (isdigit(*p) && *p >= '5') {
        if (m == limit) {
            return -1;
        }
        ++m;
    }
    while (isdigit(*p)) {
        ++p;
    }
    if (*p) {
        return -1;
    }
    rv = neg ? (int64)((uint64_t)0 - m) : (int64)m;
    return 0;
}

// returns true if a value bound as money is a number bound in the binary format of money; strings are sent as text
// for the server to read in the session's lc_monetary format (ex: "$1,000.50")
static bool qpg_is_money_number(QoreValue v) {
    qore_type_t t = v.getType();
    return t == NT_INT || t == NT_FLOAT || t == NT_NUMBER;
}

static QoreValue qpg_data_cash(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    // an int8 in the smallest unit of the currency of the session's lc_monetary setting
    int64 v = MSBi8(*((uint64_t*)data));
    return qpg_money_to_number(v, conn->getMoneyFracDigits());
}

static QoreValue qpg_data_macaddr(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    QoreStringNode* str = new QoreStringNode;
    for (int i = 0; i < 5; i++) {
        str->concatHex((char*)data + i, 1);
        str->concat(':');
    }
    str->concatHex((char*)data+5, 1);
    return str;
}

static QoreValue qpg_data_inet(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    qore_pg_inet_struct *is = (qore_pg_inet_struct *)data;

    QoreStringNode* str = new QoreStringNode();
    if (is->family == PGSQL_AF_INET) {
        for (int i = 0, e = is->length - 1; i < e; i++)
            str->sprintf("%d.", is->ipaddr[i]);
        str->sprintf("%d/%d", is->ipaddr[3], is->bits);
    } else {
        short *sp;
        int i, val, e, last = 0;
        if (type == CIDROID)
            e = is->bits / 8;
        else
            e = is->length;
        if (e == 16) {
            e -= 2;
            last = 1;
        }
        for (i = 0; i < e; i += 2) {
            sp = (short *)&is->ipaddr[i];
            val = ntohs(*sp);
            str->sprintf("%x:", val);
        }
        if (last) {
            sp = (short *)&is->ipaddr[i];
            val = ntohs(*sp);
            str->sprintf("%x", val);
        } else
            str->concat(':');
        str->sprintf("/%d", is->bits);
    }
    return str;
}

static QoreValue qpg_data_tid(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    qore_pg_tuple_id *ti = (qore_pg_tuple_id *)data;
    unsigned block = ntohl(ti->block);
    unsigned index = ntohs(ti->index);
    QoreStringNode* str = new QoreStringNode;
    str->sprintf("(%u,%u)", block, index);
    return str;
}

static QoreValue qpg_data_bit(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    qore_pg_bit *bp = (qore_pg_bit *)data;
    int num = (ntohl(bp->size) - 1) / 8 + 1;
    BinaryNode* b = new BinaryNode;
    b->append(bp->data, num);
    return b;
}

static QoreValue qpg_data_point(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    Point p;
    assign_point(p, (Point*)data);
    QoreStringNode* str = new QoreStringNode;
    str->sprintf("%g,%g", p.x, p.y);
    return str;
}

static QoreValue qpg_data_lseg(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    Point p;
    assign_point(p, &((LSEG *)data)->p[0]);
    QoreStringNode* str = new QoreStringNode;
    str->sprintf("(%g,%g),", p.x, p.y);
    assign_point(p, &((LSEG *)data)->p[1]);
    str->sprintf("(%g,%g)", p.x, p.y);
    return str;
}

// NOTE: This is functionally identical to LSEG above
static QoreValue qpg_data_box(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    Point p0, p1;
    assign_point(p0, &((BOX *)data)->high);
    assign_point(p1, &((BOX *)data)->low);
    QoreStringNode* str = new QoreStringNode;
    str->sprintf("(%g,%g),(%g,%g)", p0.x, p0.y, p1.x, p1.y);
    return str;
}

static QoreValue qpg_data_path(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    unsigned npts = ntohl(*((int*)((char*)data + 1)));
    bool closed = ntohl(*((char*)data));
    //printd(5, "npts: %d closed: %d\n", npts, closed);
    QoreStringNode* str = new QoreStringNode();
    str->concat(closed ? '(' : '[');
    Point p;
    for (unsigned i = 0; i < npts; ++i) {
        assign_point(p, (Point*)(((char*)data) + 5 + (sizeof(Point)) * i));
        str->sprintf("(%g,%g)", p.x, p.y);
        if (i != (npts - 1))
            str->concat(',');
    }
    str->concat(closed ? ')' : ']');
    return str;
}

static QoreValue qpg_data_polygon(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    unsigned npts = ntohl(*((int*)data));
    QoreStringNode* str = new QoreStringNode('(');
    Point p;
    for (unsigned i = 0; i < npts; ++i) {
        assign_point(p, (Point*)(((char*)data) + 4 + (sizeof(Point)) * i));
        str->sprintf("(%g,%g)", p.x, p.y);
        if (i != (npts - 1))
            str->concat(',');
    }
    str->concat(')');
    return str;
}

static QoreValue qpg_data_circle(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    //printd(5, "qpg_data_circle(row: %d, col: %d, type: %d) this: %p len: %d\n", row, col, type, this, len);
    QoreStringNode* str = new QoreStringNode;
    Point p;
    assign_point(p, &((CIRCLE *)data)->center);
    double radius = MSBf8(((CIRCLE *)data)->radius);
    str->sprintf("<(%g,%g),%g>", p.x, p.y, radius);
    return str;
}

static QoreValue qpg_data_uuid(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    // UUID is 16 bytes in binary format
    if (len != 16) {
        return new QoreStringNode(data, len, enc);
    }
    unsigned char* uuid = (unsigned char*)data;
    QoreStringNode* str = new QoreStringNode;
    str->sprintf("%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        uuid[0], uuid[1], uuid[2], uuid[3],
        uuid[4], uuid[5],
        uuid[6], uuid[7],
        uuid[8], uuid[9],
        uuid[10], uuid[11], uuid[12], uuid[13], uuid[14], uuid[15]);
    return str;
}

//! Converts an IEEE 754 half-precision (16-bit) float to double
static double half_to_double(uint16_t h) {
    uint32_t sign = (h >> 15) & 0x1;
    uint32_t exponent = (h >> 10) & 0x1f;
    uint32_t mantissa = h & 0x3ff;

    double result;
    if (exponent == 0) {
        // subnormal or zero
        result = std::ldexp((double)mantissa, -24);
    } else if (exponent == 31) {
        // inf or NaN
        if (mantissa == 0) {
            result = std::numeric_limits<double>::infinity();
        } else {
            result = std::numeric_limits<double>::quiet_NaN();
        }
    } else {
        // normalized
        result = std::ldexp((double)(mantissa + 1024), exponent - 25);
    }
    return sign ? -result : result;
}

//! Converts pgvector binary format to Qore list<float>
/** Binary format: [int16: dim][int16: unused][float4 x dim: elements]
*/
static QoreValue qpg_data_vector(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    if (len < 4) {
        return new QoreStringNode(data, len, enc);
    }
    int16_t dim = ntohs(*((int16_t*)data));
    // skip unused field at data + 2

    if (dim < 0) {
        return new QoreStringNode(data, len, enc);
    }
    int expected_len = 4 + dim * (int)sizeof(float);
    if (len < expected_len) {
        return new QoreStringNode(data, len, enc);
    }

    ReferenceHolder<QoreListNode> l(new QoreListNode(floatTypeInfo), nullptr);
    float* elements = (float*)(data + 4);
    for (int i = 0; i < dim; ++i) {
        float val = MSBf4(elements[i]);
        l->push((double)val, nullptr);
    }
    return l.release();
}

//! Converts pgvector halfvec binary format to Qore list<float>
/** Binary format: [int16: dim][int16: unused][uint16 (IEEE 754 half) x dim: elements]
*/
static QoreValue qpg_data_halfvec(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    if (len < 4) {
        return new QoreStringNode(data, len, enc);
    }
    int16_t dim = ntohs(*((int16_t*)data));
    // skip unused field at data + 2

    if (dim < 0) {
        return new QoreStringNode(data, len, enc);
    }
    int expected_len = 4 + dim * 2;
    if (len < expected_len) {
        return new QoreStringNode(data, len, enc);
    }

    ReferenceHolder<QoreListNode> l(new QoreListNode(floatTypeInfo), nullptr);
    uint16_t* elements = (uint16_t*)(data + 4);
    for (int i = 0; i < dim; ++i) {
        uint16_t raw = ntohs(elements[i]);
        double val = half_to_double(raw);
        l->push(val, nullptr);
    }
    return l.release();
}

//! Converts pgvector sparsevec binary format to Qore hash
/** Binary format: [int32: dim][int32: nnz][int32 x nnz: indices][float4 x nnz: values]
*/
static QoreValue qpg_data_sparsevec(char* data, int type, int len, QorePGConnection* conn, const QoreEncoding* enc) {
    if (len < 8) {
        return new QoreStringNode(data, len, enc);
    }
    int32_t dim = ntohl(*((int32_t*)data));
    int32_t nnz = ntohl(*((int32_t*)(data + 4)));

    if (nnz < 0) {
        return new QoreStringNode(data, len, enc);
    }
    int expected_len = 8 + nnz * (int)(sizeof(int32_t) + sizeof(float));
    if (len < expected_len) {
        return new QoreStringNode(data, len, enc);
    }

    ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), nullptr);
    h->setKeyValue("dim", (int64)dim, nullptr);
    h->setKeyValue("nnz", (int64)nnz, nullptr);

    ReferenceHolder<QoreListNode> indices(new QoreListNode(bigIntTypeInfo), nullptr);
    ReferenceHolder<QoreListNode> values(new QoreListNode(floatTypeInfo), nullptr);

    int32_t* idx_ptr = (int32_t*)(data + 8);
    float* val_ptr = (float*)(data + 8 + nnz * sizeof(int32_t));

    for (int i = 0; i < nnz; ++i) {
        indices->push((int64)ntohl(idx_ptr[i]), nullptr);
        float val = MSBf4(val_ptr[i]);
        values->push((double)val, nullptr);
    }

    h->setKeyValue("indices", indices.release(), nullptr);
    h->setKeyValue("values", values.release(), nullptr);
    return h.release();
}

//! Converts a Qore list of floats to pgvector text format "[1.5,2.3,4.1]"
static QoreString* qpg_vector_to_text(const QoreListNode* l) {
    std::unique_ptr<QoreString> str(new QoreString("["));
    ConstListIterator li(l);
    while (li.next()) {
        if (!li.first()) {
            str->concat(',');
        }
        QoreValue v = li.getValue();
        str->sprintf("%.9g", v.getAsFloat());
    }
    str->concat(']');
    return str.release();
}

// static initialization
void QorePgsqlStatement::static_init() {
    data_map[BOOLOID]        = qpg_data_bool;
    data_map[BYTEAOID]       = qpg_data_bytea;
    data_map[CHAROID]        = qpg_data_char;
    data_map[BPCHAROID]      = qpg_data_char;

    // treat UNKNOWNOID as string
    data_map[UNKNOWNOID]     = qpg_data_char;

    data_map[INT8OID]        = qpg_data_int8;
    data_map[INT4OID]        = qpg_data_int4;
    data_map[OIDOID]         = qpg_data_int4;
    data_map[XIDOID]         = qpg_data_int4;
    data_map[CIDOID]         = qpg_data_int4;
    //data_map[REGPROCOID]     = qpg_data_int4;
    data_map[INT2OID]        = qpg_data_int2;
    data_map[TEXTOID]        = qpg_data_text;
    data_map[VARCHAROID]     = qpg_data_text;
    data_map[NAMEOID]        = qpg_data_text;
    data_map[FLOAT4OID]      = qpg_data_float4;
    data_map[FLOAT8OID]      = qpg_data_float8;
    data_map[ABSTIMEOID]     = qpg_data_abstime;
    data_map[RELTIMEOID]     = qpg_data_reltime;

    data_map[TIMESTAMPOID]   = qpg_data_timestamp;
    data_map[TIMESTAMPTZOID] = qpg_data_timestamptz;
    data_map[DATEOID]        = qpg_data_date;
    data_map[INTERVALOID]    = qpg_data_interval;
    data_map[TIMEOID]        = qpg_data_time;
    data_map[TIMETZOID]      = qpg_data_timetz;
    data_map[TINTERVALOID]   = qpg_data_tinterval;
    data_map[NUMERICOID]     = qpg_data_numeric;
    data_map[CASHOID]        = qpg_data_cash;
    data_map[MACADDROID]     = qpg_data_macaddr;
    data_map[INETOID]        = qpg_data_inet;
    data_map[CIDROID]        = qpg_data_inet;
    data_map[TIDOID]         = qpg_data_tid;
    data_map[BITOID]         = qpg_data_bit;
    data_map[VARBITOID]      = qpg_data_bit;
    data_map[POINTOID]       = qpg_data_point;
    data_map[LSEGOID]        = qpg_data_lseg;
    data_map[BOXOID]         = qpg_data_box;
    data_map[PATHOID]        = qpg_data_path;
    data_map[POLYGONOID]     = qpg_data_polygon;
    data_map[CIRCLEOID]      = qpg_data_circle;
    data_map[XMLOID]         = qpg_data_text;
    data_map[JSONOID]        = qpg_data_text;
    data_map[JSONBOID]       = qpg_data_jsonb;
    data_map[UUIDOID]        = qpg_data_uuid;

    //data_map[INT2VECTOROID]  = qpg_data_int2vector;
    //data_map[OIDVECTOROID]   = qpg_data_oidvector;

    //array_data_map[INT2VECTOROID] = std::make_pair(INT2OID, qpg_data_int2);
    // NOTE: the casts are necessary with SunPro CC 5.8...
    array_data_map[QPGT_INT4ARRAYOID]         = std::make_pair(INT4OID, (qore_pg_data_func_t)qpg_data_int4);
    array_data_map[QPGT_CIRCLEARRAYOID]       = std::make_pair(CIRCLEOID, (qore_pg_data_func_t)qpg_data_circle);
    array_data_map[QPGT_MONEYARRAYOID]        = std::make_pair(CASHOID, (qore_pg_data_func_t)qpg_data_cash);
    array_data_map[QPGT_BOOLARRAYOID]         = std::make_pair(BOOLOID, (qore_pg_data_func_t)qpg_data_bool);
    array_data_map[QPGT_BYTEAARRAYOID]        = std::make_pair(BYTEAOID, (qore_pg_data_func_t)qpg_data_bytea);
    array_data_map[QPGT_NAMEARRAYOID]         = std::make_pair(NAMEOID, (qore_pg_data_func_t)qpg_data_text);
    array_data_map[QPGT_INT2ARRAYOID]         = std::make_pair(INT2OID, (qore_pg_data_func_t)qpg_data_int2);
    //array_data_map[QPGT_INT2VECTORARRAYOID]   = std::make_pair(OID, (qore_pg_data_func_t)qpg_data_);
    //array_data_map[QPGT_REGPROCARRAYOID]      = std::make_pair(OID, (qore_pg_data_func_t)qpg_data_);
    array_data_map[QPGT_TEXTARRAYOID]         = std::make_pair(TEXTOID, (qore_pg_data_func_t)qpg_data_text);
    array_data_map[QPGT_OIDARRAYOID]          = std::make_pair(OIDOID, (qore_pg_data_func_t)qpg_data_int4);
    array_data_map[QPGT_TIDARRAYOID]          = std::make_pair(TIDOID, (qore_pg_data_func_t)qpg_data_tid);
    array_data_map[QPGT_XIDARRAYOID]          = std::make_pair(XIDOID, (qore_pg_data_func_t)qpg_data_int4);
    array_data_map[QPGT_CIDARRAYOID]          = std::make_pair(CIDOID, (qore_pg_data_func_t)qpg_data_int4);
    //array_data_map[QPGT_OIDVECTORARRAYOID]    = std::make_pair(OID, (qore_pg_data_func_t)qpg_data_);
    array_data_map[QPGT_BPCHARARRAYOID]       = std::make_pair(BPCHAROID, (qore_pg_data_func_t)qpg_data_char);
    array_data_map[QPGT_VARCHARARRAYOID]      = std::make_pair(VARCHAROID, (qore_pg_data_func_t)qpg_data_text);
    array_data_map[QPGT_INT8ARRAYOID]         = std::make_pair(INT8OID, (qore_pg_data_func_t)qpg_data_int8);
    array_data_map[QPGT_POINTARRAYOID]        = std::make_pair(POINTOID, (qore_pg_data_func_t)qpg_data_point);
    array_data_map[QPGT_LSEGARRAYOID]         = std::make_pair(LSEGOID, (qore_pg_data_func_t)qpg_data_lseg);
    array_data_map[QPGT_PATHARRAYOID]         = std::make_pair(PATHOID, (qore_pg_data_func_t)qpg_data_path);
    array_data_map[QPGT_BOXARRAYOID]          = std::make_pair(BOXOID, (qore_pg_data_func_t)qpg_data_box);
    array_data_map[QPGT_FLOAT4ARRAYOID]       = std::make_pair(FLOAT4OID, (qore_pg_data_func_t)qpg_data_float4);
    array_data_map[QPGT_FLOAT8ARRAYOID]       = std::make_pair(FLOAT8OID, (qore_pg_data_func_t)qpg_data_float8);
    array_data_map[QPGT_ABSTIMEARRAYOID]      = std::make_pair(ABSTIMEOID, (qore_pg_data_func_t)qpg_data_abstime);
    array_data_map[QPGT_RELTIMEARRAYOID]      = std::make_pair(RELTIMEOID, (qore_pg_data_func_t)qpg_data_reltime);
    array_data_map[QPGT_TINTERVALARRAYOID]    = std::make_pair(TINTERVALOID, (qore_pg_data_func_t)qpg_data_tinterval);
    array_data_map[QPGT_POLYGONARRAYOID]      = std::make_pair(POLYGONOID, (qore_pg_data_func_t)qpg_data_polygon);
    //array_data_map[QPGT_ACLITEMARRAYOID]      = std::make_pair(OID, (qore_pg_data_func_t)qpg_data_);
    array_data_map[QPGT_MACADDRARRAYOID]      = std::make_pair(MACADDROID, (qore_pg_data_func_t)qpg_data_macaddr);
    array_data_map[QPGT_INETARRAYOID]         = std::make_pair(INETOID, (qore_pg_data_func_t)qpg_data_inet);
    array_data_map[QPGT_CIDRARRAYOID]         = std::make_pair(CIDROID, (qore_pg_data_func_t)qpg_data_inet);
    array_data_map[QPGT_TIMESTAMPARRAYOID]    = std::make_pair(TIMESTAMPOID, (qore_pg_data_func_t)qpg_data_timestamp);
    array_data_map[QPGT_DATEARRAYOID]         = std::make_pair(DATEOID, (qore_pg_data_func_t)qpg_data_date);
    array_data_map[QPGT_TIMEARRAYOID]         = std::make_pair(TIMEOID, (qore_pg_data_func_t)qpg_data_time);
    array_data_map[QPGT_TIMESTAMPTZARRAYOID]  = std::make_pair(TIMESTAMPTZOID, (qore_pg_data_func_t)qpg_data_timestamptz);
    array_data_map[QPGT_INTERVALARRAYOID]     = std::make_pair(INTERVALOID, (qore_pg_data_func_t)qpg_data_interval);
    array_data_map[QPGT_NUMERICARRAYOID]      = std::make_pair(NUMERICOID, (qore_pg_data_func_t)qpg_data_numeric);
    array_data_map[QPGT_TIMETZARRAYOID]       = std::make_pair(TIMETZOID, (qore_pg_data_func_t)qpg_data_timetz);
    array_data_map[QPGT_BITARRAYOID]          = std::make_pair(BITOID, (qore_pg_data_func_t)qpg_data_bit);
    array_data_map[QPGT_VARBITARRAYOID]       = std::make_pair(VARBITOID, (qore_pg_data_func_t)qpg_data_bit);
    //array_data_map[QPGT_REFCURSORARRAYOID]    = std::make_pair(OID, (qore_pg_data_func_t)qpg_data_);
    //array_data_map[QPGT_REGPROCEDUREARRAYOID] = std::make_pair(OID, (qore_pg_data_func_t)qpg_data_);
    //array_data_map[QPGT_REGOPERARRAYOID]      = std::make_pair(OID, (qore_pg_data_func_t)qpg_data_);
    //array_data_map[QPGT_REGOPERATORARRAYOID]  = std::make_pair(OID, (qore_pg_data_func_t)qpg_data_);
    //array_data_map[QPGT_REGCLASSARRAYOID]     = std::make_pair(OID, (qore_pg_data_func_t)qpg_data_);
    //array_data_map[QPGT_REGTYPEARRAYOID]      = std::make_pair(OID, (qore_pg_data_func_t)qpg_data_);
    //array_data_map[QPGT_ANYARRAYOID]          = std::make_pair(OID, (qore_pg_data_func_t)qpg_data_);
    array_data_map[XMLARRAYOID]              = std::make_pair(XMLOID, (qore_pg_data_func_t)qpg_data_text);
    array_data_map[JSONARRAYOID]             = std::make_pair(JSONOID, (qore_pg_data_func_t)qpg_data_text);
    array_data_map[JSONBARRAYOID]            = std::make_pair(JSONBOID, (qore_pg_data_func_t)qpg_data_jsonb);
    array_data_map[QPGT_UUIDARRAYOID]        = std::make_pair(UUIDOID, (qore_pg_data_func_t)qpg_data_uuid);

    array_type_map[INT4OID]                      = QPGT_INT4ARRAYOID;
    array_type_map[CIRCLEOID]                    = QPGT_CIRCLEARRAYOID;
    array_type_map[CASHOID]                      = QPGT_MONEYARRAYOID;
    array_type_map[BOOLOID]                      = QPGT_BOOLARRAYOID;
    array_type_map[BYTEAOID]                     = QPGT_BYTEAARRAYOID;
    array_type_map[NAMEOID]                      = QPGT_NAMEARRAYOID;
    array_type_map[INT2OID]                      = QPGT_INT2ARRAYOID;
    array_type_map[TEXTOID]                      = QPGT_TEXTARRAYOID;
    array_type_map[OIDOID]                       = QPGT_OIDARRAYOID;
    array_type_map[TIDOID]                       = QPGT_TIDARRAYOID;
    array_type_map[XIDOID]                       = QPGT_XIDARRAYOID;
    array_type_map[CIDOID]                       = QPGT_CIDARRAYOID;
    array_type_map[BPCHAROID]                    = QPGT_BPCHARARRAYOID;
    array_type_map[VARCHAROID]                   = QPGT_VARCHARARRAYOID;
    array_type_map[INT8OID]                      = QPGT_INT8ARRAYOID;
    array_type_map[POINTOID]                     = QPGT_POINTARRAYOID;
    array_type_map[LSEGOID]                      = QPGT_LSEGARRAYOID;
    array_type_map[PATHOID]                      = QPGT_PATHARRAYOID;
    array_type_map[BOXOID]                       = QPGT_BOXARRAYOID;
    array_type_map[FLOAT4OID]                    = QPGT_FLOAT4ARRAYOID;
    array_type_map[FLOAT8OID]                    = QPGT_FLOAT8ARRAYOID;
    array_type_map[ABSTIMEOID]                   = QPGT_ABSTIMEARRAYOID;
    array_type_map[RELTIMEOID]                   = QPGT_RELTIMEARRAYOID;
    array_type_map[TINTERVALOID]                 = QPGT_TINTERVALARRAYOID;
    array_type_map[POLYGONOID]                   = QPGT_POLYGONARRAYOID;
    array_type_map[MACADDROID]                   = QPGT_MACADDRARRAYOID;
    array_type_map[INETOID]                      = QPGT_INETARRAYOID;
    array_type_map[CIDROID]                      = QPGT_CIDRARRAYOID;
    array_type_map[TIMESTAMPOID]                 = QPGT_TIMESTAMPARRAYOID;
    array_type_map[DATEOID]                      = QPGT_DATEARRAYOID;
    array_type_map[TIMEOID]                      = QPGT_TIMEARRAYOID;
    array_type_map[TIMESTAMPTZOID]               = QPGT_TIMESTAMPTZARRAYOID;
    array_type_map[INTERVALOID]                  = QPGT_INTERVALARRAYOID;
    array_type_map[NUMERICOID]                   = QPGT_NUMERICARRAYOID;
    array_type_map[TIMETZOID]                    = QPGT_TIMETZARRAYOID;
    array_type_map[BITOID]                       = QPGT_BITARRAYOID;
    array_type_map[VARBITOID]                    = QPGT_VARBITARRAYOID;
    array_type_map[XMLOID]                       = XMLARRAYOID;
    array_type_map[JSONOID]                      = JSONARRAYOID;
    array_type_map[JSONBOID]                     = JSONBARRAYOID;
    array_type_map[UUIDOID]                      = QPGT_UUIDARRAYOID;
}

QorePgsqlStatement::QorePgsqlStatement(QorePGConnection* r_conn, const QoreEncoding* r_enc)
    : res(0), nParams(0), allocated(0), paramTypes(0), paramValues(0),
        paramLengths(0), paramFormats(0), paramArray(0), conn(r_conn), enc(r_enc), array_size(-1) {
}

QorePgsqlStatement::QorePgsqlStatement(Datasource* ds)
    : res(0), nParams(0), allocated(0), paramTypes(0), paramValues(0),
        paramLengths(0), paramFormats(0), paramArray(0), conn((QorePGConnection*)ds->getPrivateData()),
        enc(ds->getQoreEncoding()), array_size(-1) {
}

QorePgsqlStatement::~QorePgsqlStatement() {
    reset();
}

void QorePgsqlStatement::reset() {
    result_committed = false;
    cmd_tuples = -1;
    if (res) {
        PQclear(res);
        res = 0;
    }
    money_frac_digits_read = false;
    unknown_cols.clear();
    unknown_texts.clear();
    unknown_records.clear();
    unknown_record_arrays.clear();
    resetParams();
}

void QorePgsqlStatement::resetParams() {
    if (allocated) {
        parambuf_list_t::iterator i = parambuf_list.begin();
        for (int j = 0; j < nParams; ++i, ++j) {
            //printd(5, "QorePgsqlStatement::reset() deleting type %d (NUMERICOID = %d)\n", paramTypes[j], NUMERICOID);
            if (paramFormats[j] == 0 && !paramArray[j] && (*i)->str) {
                // free text-format scalar bind string buffers (TEXTOID, typed text binds, etc.)
                free((*i)->str);
            } else if (paramTypes[j] == NUMERICOID && (*i)->num) {
                //printd(5, "QorePgsqlStatement::reset() deleting num: %p\n", (*i)->num);
                delete (*i)->num;
            } else if (paramArray[j] && (*i)->ptr) {
                free((*i)->ptr);
            }
            delete *i;
        }
        // delete any remaining parambufs beyond nParams (e.g. from an error in add())
        while (i != parambuf_list.end()) {
            delete *i;
            ++i;
        }

        parambuf_list.clear();

        free(paramTypes);
        paramTypes = 0;

        free(paramValues);
        paramValues = 0;

        free(paramLengths);
        paramLengths = 0;

        free(paramFormats);
        paramFormats = 0;

        free(paramArray);
        paramArray = 0;

        allocated = 0;
        nParams = 0;
    }
    array_size = -1;
}

int QorePgsqlStatement::rowsAffected() {
    if (cmd_tuples >= 0) {
        return cmd_tuples;
    }
    assert(res);
    return atoi(PQcmdTuples(res));
}

bool QorePgsqlStatement::hasResultData() {
   return PQnfields(res);
}

QoreListNode* QorePgsqlStatement::getArray(int type, qore_pg_data_func_t func, char*& array_data, int current,
        int ndim, int dim[]) {
    //printd(5, "getArray(type: %d, array_data: %p, current: %d, ndim: %d, dim[%d]: %d)\n", type, array_data, current,
    //  ndim, current, dim[current]);
    QoreListNode* l = new QoreListNode(autoTypeInfo);

    // PostgreSQL encodes an empty array with zero dimensions. There is no
    // dimension entry to inspect or recurse into in this case.
    if (!ndim) {
        return l;
    }

    if (current != (ndim - 1)) {
        for (int i = 0; i < dim[current]; ++i)
            l->push(getArray(type, func, array_data, current + 1, ndim, dim), nullptr);
    } else
        for (int i = 0; i < dim[current]; ++i) {
            int length = ntohl(*((uint32_t*)(array_data)));
            //printd(5, "length: %d\n", length);
            array_data += 4;
            if (length == -1) // NULL value
                l->push(null(), nullptr);
            else {
                l->push(func(array_data, type, length, conn, enc), nullptr);
                array_data += length;
            }
        }

    return l;
}

//! reads the sizes of the dimensions of a binary array; returns their number, or -1 if an exception was raised
static int qpg_get_array_dims(const void* data, int len, int (&dim)[MAXDIM], ExceptionSink* xsink) {
    const qore_pg_array_header* ah = static_cast<const qore_pg_array_header*>(data);
    int ndim = len < 12 ? -1 : static_cast<int>(ntohl(ah->ndim));
    if (ndim < 0 || ndim > MAXDIM || len < 12 + 8 * ndim) {
        xsink->raiseException("DBI:PGSQL:TYPE-ERROR", "malformed binary array: %d bytes with %d dimensions", len, ndim);
        return -1;
    }
    for (int i = 0; i < ndim; ++i) {
        dim[i] = static_cast<int>(ntohl(ah->info[i].dim));
    }
    return ndim;
}

// converts from PostgreSQL data types to Qore data
QoreValue QorePgsqlStatement::getValue(int row, int col, ExceptionSink *xsink) {
    void* data = PQgetvalue(res, row, col);
    int type = PQftype(res, col);
    //int mod = PQfmod(res, col);
    int len = PQgetlength(res, row, col);

    //printd(5, "QorePgsqlStatement::getValue(row: %d, col: %d) type: %d this: %p len: %d\n", row, col, type, this, len);
    //do_output((char*)data, len);
    assert(row >= 0);

    if (PQgetisnull(res, row, col))
        return null();

    qore_pg_data_map_t::const_iterator i = data_map.find(type);
    if (i != data_map.end()) {
        return i->second((char*)data, type, len, conn, enc);
    }

    // check per-connection extension types (pgvector, etc.)
    qore_pg_data_func_t ext_func = conn->getExtensionDataFunc(type);
    if (ext_func) {
        return ext_func((char*)data, type, len, conn, enc);
    }

    // otherwise, see if it's an array
    qore_pg_array_data_map_t::const_iterator ai = array_data_map.find(type);
    if (ai == array_data_map.end()) {
        // check per-connection extension array types
        int ext_elem_oid;
        qore_pg_data_func_t ext_arr_func;
        if (conn->getExtensionArrayDataFunc(type, ext_elem_oid, ext_arr_func)) {
            int dim[MAXDIM];
            int ndim = qpg_get_array_dims(data, len, dim, xsink);
            if (ndim < 0) {
                return QoreValue();
            }
            char* array_data = ((char*)data) + 12 + 8 * ndim;
            return getArray(ext_elem_oid, ext_arr_func, array_data, 0, ndim, dim);
        }
        // check pre-converted text fallback for types not decoded natively (qore#10280)
        auto ui = unknown_cols.find(col);
        if (ui != unknown_cols.end()) {
            const UnknownColumnData& ucol = ui->second;
            if (ucol.is_array) {
                assert(static_cast<size_t>(row) < ucol.array_rows.size());
                const UnknownArrayCell& cell = ucol.array_rows[row];
                if (cell.dims.empty()) {
                    return new QoreListNode(autoTypeInfo);
                }
                size_t elem_idx = 0;
                QoreListNode* list = buildUnknownArrayList(cell, 0, elem_idx, xsink);
                return *xsink ? QoreValue() : QoreValue(list);
            }
            assert(static_cast<size_t>(row) < ucol.scalar_rows.size());
            const UnknownValueSlot& slot = ucol.scalar_rows[row];
            if (slot.kind == UnknownSlotKind::Null) {
                return null();
            }
            QoreStringNode* str = formatUnknownSlot(slot, xsink);
            return *xsink ? QoreValue() : QoreValue(str);
        }
        xsink->raiseException("DBI:PGSQL:TYPE-ERROR", "don't know how to handle type ID: %d", type);
        return QoreValue();
    }

    //printd(5, "QorePgsqlStatement::getValue(row: %d, col: %d) ARRAY type: %d this: %p len: %d\n", row, col, type, this, len);
    int dim[MAXDIM];
    int ndim = qpg_get_array_dims(data, len, dim, xsink);
    if (ndim < 0) {
        return QoreValue();
    }

    char* array_data = ((char*)data) + 12 + 8 * ndim;
    return getArray(ai->second.first, ai->second.second, array_data, 0, ndim, dim);
}

void QorePgsqlStatement::setupColumnNames(strvec_t& cvec, int num_columns) {
    std::unordered_set<std::string> used_names;
    used_names.reserve(num_columns);
    for (int i = 0; i < num_columns; ++i) {
        const char* name = PQfname(res, i);
        std::string col_name = name;

        unsigned num = 1;
        while (used_names.find(col_name) != used_names.end()) {
            QoreStringMaker tmp("%s_%d", name, num++);
            col_name = tmp.c_str();
        }
        used_names.insert(col_name);
        cvec.push_back(col_name);
    }
}

void QorePgsqlStatement::setupColumns(QoreHashNode& h, strvec_t& cvec, int num_columns) {
    setupColumnNames(cvec, num_columns);
    for (const std::string& name : cvec) {
        HashAssignmentHelper hah(h, name.c_str());
        hah.assign(new QoreListNode(autoTypeInfo), 0);
    }
}

QoreHashNode* QorePgsqlStatement::getOutputHash(ExceptionSink* xsink, bool cols, int* start, int maxrows) {
    assert(res);
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), xsink);

    int num_columns = PQnfields(res);

    //printd(5, "QorePgsqlStatement::getOutputHash() num_columns: %d num_rows: %d\n", num_columns, PQntuples(res));

    int i = start ? *start : 0;

    int nt = PQntuples(res);
    int max = maxrows < 0 ? nt : (i + maxrows > nt ? nt : i + maxrows);

    strvec_t cvec;

    if (cols || (i < max)) {
        // assign unique column names
        cvec.reserve(num_columns);
        setupColumns(**h, cvec, num_columns);
    }

    for (; i < max; ++i) {
        // Check for interrupt periodically during fetch (every 100 rows)
        if ((i % 100) == 0 && qore_check_cancel(xsink)) {
            return nullptr;
        }
        for (int j = 0; j < num_columns; ++j) {
            ValueHolder n(getValue(i, j, xsink), xsink);
            if (!n || *xsink)
                return nullptr;

            QoreListNode* l = h->getKeyValue(cvec[j].c_str()).get<QoreListNode>();
            l->push(n.release(), xsink);
        }
    }
    if (start)
        *start = i;
    return h.release();
}

#if defined(QDBI_METHOD_SELECT_COLUMNAR) || defined(QDBI_METHOD_STMT_FETCH_COLUMNAR)
QoreColumnarResult* QorePgsqlStatement::getOutputColumnar(ExceptionSink* xsink, bool cols, int* start,
        int maxrows) {
    assert(res);

    int num_columns = PQnfields(res);
    int i = start ? *start : 0;

    int nt = PQntuples(res);
    int max = maxrows < 0 ? nt : (i + maxrows > nt ? nt : i + maxrows);
    int row_count = max - i;

    strvec_t cvec;
    if (cols || (i < max)) {
        cvec.reserve(num_columns);
        setupColumnNames(cvec, num_columns);
    }

    ReferenceHolder<QoreColumnarResult> rv(new QoreColumnarResult, xsink);
    for (int j = 0; j < num_columns && !cvec.empty(); ++j) {
        if (j && !(j % 100) && qore_check_cancel(xsink, "building PostgreSQL columnar result")) {
            return nullptr;
        }

        Oid oid = PQftype(res, j);
        int fmod = PQfmod(res, j);
        QoreBufferElementType buffer_type = QoreBufferElementType::Invalid;
        QoreColumnarColumnType column_type = QoreColumnarColumnType::Auto;
        std::string native_type = qpg_get_columnar_native_type(oid, fmod, conn);
        if (qpg_get_columnar_buffer_type(oid, buffer_type, column_type)) {
            bool nullable = false;
            for (int r = i; r < max; ++r) {
                if (r != i && !((r - i) % 100) && qore_check_cancel(xsink,
                        "scanning PostgreSQL column nulls")) {
                    return nullptr;
                }
                if (PQgetisnull(res, r, j)) {
                    nullable = true;
                    break;
                }
            }

            if (buffer_type == QoreBufferElementType::String) {
                ReferenceHolder<QoreListNode> list(new QoreListNode(autoTypeInfo), xsink);
                for (int r = i; r < max; ++r) {
                    if (r != i && !((r - i) % 100) && qore_check_cancel(xsink,
                            "building PostgreSQL string column")) {
                        return nullptr;
                    }
                    ValueHolder n(getValue(r, j, xsink), xsink);
                    if (*xsink) {
                        return nullptr;
                    }
                    list->push(n.release(), xsink);
                    if (*xsink) {
                        return nullptr;
                    }
                }

                ReferenceHolder<QoreBufferNode> buffer(new QoreBufferNode(buffer_type, nullable, *list, xsink),
                    xsink);
                if (*xsink) {
                    return nullptr;
                }
                if (rv->addColumn(cvec[j].c_str(), buffer.release(), column_type, buffer_type, nullable,
                        native_type.c_str(), xsink)) {
                    return nullptr;
                }
                continue;
            }

            ReferenceHolder<QoreBufferNode> buffer(new QoreBufferNode(buffer_type, nullable, row_count), xsink);
            switch (buffer_type) {
                case QoreBufferElementType::Bool:
                    for (int r = i; r < max; ++r) {
                        if (r != i && !((r - i) % 100) && qore_check_cancel(xsink,
                                "building PostgreSQL boolean column")) {
                            return nullptr;
                        }
                        size_t out = static_cast<size_t>(r - i);
                        if (PQgetisnull(res, r, j)) {
                            if (buffer->setEntry(out, QoreValue(), xsink)) {
                                return nullptr;
                            }
                        } else if (buffer->setEntry(out, QoreValue(PQgetvalue(res, r, j)[0] != 0), xsink)) {
                            return nullptr;
                        }
                    }
                    break;
                case QoreBufferElementType::Int16: {
                    int16_t* dest = static_cast<int16_t*>(buffer->getRawData());
                    for (int r = i; r < max; ++r) {
                        if (r != i && !((r - i) % 100) && qore_check_cancel(xsink,
                                "building PostgreSQL integer column")) {
                            return nullptr;
                        }
                        size_t out = static_cast<size_t>(r - i);
                        if (PQgetisnull(res, r, j)) {
                            if (buffer->setEntry(out, QoreValue(), xsink)) {
                                return nullptr;
                            }
                        } else {
                            dest[out] = qpg_read_int2(PQgetvalue(res, r, j));
                        }
                    }
                    break;
                }
                case QoreBufferElementType::Int32: {
                    int32_t* dest = static_cast<int32_t*>(buffer->getRawData());
                    for (int r = i; r < max; ++r) {
                        if (r != i && !((r - i) % 100) && qore_check_cancel(xsink,
                                "building PostgreSQL integer column")) {
                            return nullptr;
                        }
                        size_t out = static_cast<size_t>(r - i);
                        if (PQgetisnull(res, r, j)) {
                            if (buffer->setEntry(out, QoreValue(), xsink)) {
                                return nullptr;
                            }
                        } else {
                            dest[out] = qpg_read_int4(PQgetvalue(res, r, j));
                        }
                    }
                    break;
                }
                case QoreBufferElementType::Int64: {
                    int64_t* dest = static_cast<int64_t*>(buffer->getRawData());
                    for (int r = i; r < max; ++r) {
                        if (r != i && !((r - i) % 100) && qore_check_cancel(xsink,
                                "building PostgreSQL integer column")) {
                            return nullptr;
                        }
                        size_t out = static_cast<size_t>(r - i);
                        if (PQgetisnull(res, r, j)) {
                            if (buffer->setEntry(out, QoreValue(), xsink)) {
                                return nullptr;
                            }
                        } else {
                            dest[out] = qpg_read_int8(PQgetvalue(res, r, j));
                        }
                    }
                    break;
                }
                case QoreBufferElementType::Float32: {
                    float* dest = static_cast<float*>(buffer->getRawData());
                    for (int r = i; r < max; ++r) {
                        if (r != i && !((r - i) % 100) && qore_check_cancel(xsink,
                                "building PostgreSQL floating-point column")) {
                            return nullptr;
                        }
                        size_t out = static_cast<size_t>(r - i);
                        if (PQgetisnull(res, r, j)) {
                            if (buffer->setEntry(out, QoreValue(), xsink)) {
                                return nullptr;
                            }
                        } else {
                            dest[out] = qpg_read_float4(PQgetvalue(res, r, j));
                        }
                    }
                    break;
                }
                case QoreBufferElementType::Float64: {
                    double* dest = static_cast<double*>(buffer->getRawData());
                    for (int r = i; r < max; ++r) {
                        if (r != i && !((r - i) % 100) && qore_check_cancel(xsink,
                                "building PostgreSQL floating-point column")) {
                            return nullptr;
                        }
                        size_t out = static_cast<size_t>(r - i);
                        if (PQgetisnull(res, r, j)) {
                            if (buffer->setEntry(out, QoreValue(), xsink)) {
                                return nullptr;
                            }
                        } else {
                            dest[out] = qpg_read_float8(PQgetvalue(res, r, j));
                        }
                    }
                    break;
                }
                default:
                    assert(false);
                    break;
            }

            if (rv->addColumn(cvec[j].c_str(), buffer.release(), column_type, buffer_type, nullable,
                    native_type.c_str(), xsink)) {
                return nullptr;
            }
            continue;
        }

        ReferenceHolder<QoreListNode> list(new QoreListNode(autoTypeInfo), xsink);
        bool nullable = false;
        for (int r = i; r < max; ++r) {
            if (r != i && !((r - i) % 100) && qore_check_cancel(xsink,
                    "building PostgreSQL columnar list column")) {
                return nullptr;
            }
            if (PQgetisnull(res, r, j)) {
                nullable = true;
            }
            ValueHolder n(getValue(r, j, xsink), xsink);
            if (!n || *xsink) {
                return nullptr;
            }
            list->push(n.release(), xsink);
            if (*xsink) {
                return nullptr;
            }
        }

        if (rv->addColumn(cvec[j].c_str(), list.release(), qpg_get_columnar_column_type(oid, conn),
                QoreBufferElementType::Invalid, nullable, native_type.c_str(), xsink)) {
            return nullptr;
        }
    }

    if (start) {
        *start = max;
    }
    return rv.release();
}
#endif

QoreHashNode* QorePgsqlStatement::getSingleRow(ExceptionSink* xsink, int row) {
    int e = PQntuples(res);
    if (!e)
        return nullptr;
    if (e > 1) {
        xsink->raiseException("DBI-SELECT-ROW-ERROR", "SQL passed to selectRow() returned more than 1 row (%d "
            "rows in result set)", e);
        return nullptr;
    }

    return getSingleRowIntern(xsink, row);
}

QoreHashNode* QorePgsqlStatement::getSingleRowIntern(ExceptionSink* xsink, int row) {
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), xsink);

    int num_columns = PQnfields(res);

    for (int j = 0; j < num_columns; ++j) {
        ValueHolder n(getValue(row, j, xsink), xsink);
        if (!n || *xsink)
            return nullptr;

        const char* name = PQfname(res, j);
        HashAssignmentHelper hah(**h, name);
        if (!hah.get().isNothing()) {
            // find a unique column name
            unsigned num = 1;
            while (true) {
                QoreStringMaker tmp("%s_%d", name, num);
                hah.reassign(tmp.c_str());
                if (!hah.get().isNothing()) {
                    ++num;
                    continue;
                }
                break;
            }
        }

        hah.assign(n.release(), xsink);
    }
    return h.release();
}

QoreListNode* QorePgsqlStatement::getOutputList(ExceptionSink *xsink, int* start, int maxrows) {
    ReferenceHolder<QoreListNode> l(new QoreListNode(autoTypeInfo), xsink);

    int num_columns = PQnfields(res);

    printd(5, "QorePgsqlStatement::getOutputList() num_columns: %d num_rows: %d\n", num_columns, PQntuples(res));

    int i = start ? *start : 0;

    int nt = PQntuples(res);
    int max = maxrows < 0 ? nt : (i + maxrows > nt ? nt : i + maxrows);

    for (; i < max; ++i) {
        // Check for interrupt periodically during fetch (every 100 rows)
        if ((i % 100) == 0 && qore_check_cancel(xsink)) {
            return nullptr;
        }
        ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), xsink);
        for (int j = 0; j < num_columns; ++j) {
            ValueHolder n(getValue(i, j, xsink), xsink);
            if (!n || *xsink)
                return nullptr;

            const char* name = PQfname(res, j);
            HashAssignmentHelper hah(**h, name);
            if (!hah.get().isNothing()) {
                // find a unique column name
                unsigned num = 1;
                while (true) {
                    QoreStringMaker tmp("%s_%d", name, num);
                    hah.reassign(tmp.c_str());
                    if (!hah.get().isNothing()) {
                        ++num;
                        continue;
                    }
                    break;
                }
            }

            hah.assign(n.release(), xsink);
        }
        l->push(h.release(), xsink);
    }
    if (start)
        *start = i;

    return l.release();
}

static int check_hash_type(const QoreHashNode* h, ExceptionSink *xsink) {
    QoreValue t = h->getKeyValue("^pgtype^");
    if (t.isNothing()) {
        xsink->raiseException("DBI:PGSQL:BIND-ERROR", "missing '^pgtype^' value in bind hash");
        return -1;
    }
    if (t.getType() != NT_INT) {
        xsink->raiseException("DBI:PGSQL:BIND-ERROR", "'^pgtype^' key contains '%s' value, expecting integer",
            t.getTypeName());
        return -1;
    }
    return (int)t.getAsBigInt();
}

//! Resolves a PostgreSQL type name string to its OID
/** Handles type names with optional size modifiers like "bit(8)" or "numeric(10,2)"
    and array suffixes like "integer[]" or "bit varying(16)[]".

    @param type_name the PostgreSQL type name (case-insensitive)
    @param is_array set to true if the type name has an array suffix "[]"
    @param conn the connection context for resolving extension types (pgvector, etc.)
    @param xsink exception sink for error reporting
    @return the base scalar OID, or (Oid)-1 on error
*/
static Oid resolve_pg_type_name(const char* type_name, bool& is_array, QorePGConnection* conn,
        ExceptionSink* xsink) {
    is_array = false;

    // make a lowercase copy and strip whitespace
    QoreString tname(type_name);
    tname.trim();
    tname.tolwr();

    // check for array suffix "[]"
    if (tname.strlen() >= 2 && !strcmp(tname.c_str() + tname.strlen() - 2, "[]")) {
        is_array = true;
        tname.terminate(tname.strlen() - 2);
        tname.trim();
    }

    // strip parenthesized modifiers like (8) from "bit(8)" or (10,2) from "numeric(10,2)"
    const char* paren = strchr(tname.c_str(), '(');
    QoreString base_name;
    if (paren) {
        const char* close = strchr(paren + 1, ')');
        if (!close) {
            xsink->raiseException("DBI:PGSQL:BIND-ERROR", "unterminated type modifier in '%s'", type_name);
            return (Oid)-1;
        }
        base_name.concat(tname.c_str(), paren - tname.c_str());
        // Precision can precede WITH/WITHOUT TIME ZONE. Dropping the suffix
        // changes timestamptz/timetz binds into their zone-less counterparts.
        base_name.concat(close + 1);
        base_name.trim();
    } else {
        base_name = tname;
    }

    const char* bn = base_name.c_str();

    // integer types
    if (!strcmp(bn, "int4") || !strcmp(bn, "integer") || !strcmp(bn, "int") || !strcmp(bn, "serial")) {
        return INT4OID;
    }
    if (!strcmp(bn, "int8") || !strcmp(bn, "bigint") || !strcmp(bn, "bigserial")) {
        return INT8OID;
    }
    if (!strcmp(bn, "int2") || !strcmp(bn, "smallint") || !strcmp(bn, "smallserial")) {
        return INT2OID;
    }

    // string/char types
    if (!strcmp(bn, "text")) {
        return TEXTOID;
    }
    if (!strcmp(bn, "varchar") || !strcmp(bn, "character varying")) {
        return VARCHAROID;
    }
    if (!strcmp(bn, "bpchar") || !strcmp(bn, "character") || !strcmp(bn, "char")) {
        return BPCHAROID;
    }
    if (!strcmp(bn, "name")) {
        return NAMEOID;
    }

    // boolean
    if (!strcmp(bn, "boolean") || !strcmp(bn, "bool")) {
        return BOOLOID;
    }

    // numeric
    if (!strcmp(bn, "numeric") || !strcmp(bn, "decimal")) {
        return NUMERICOID;
    }

    // float types
    if (!strcmp(bn, "float4") || !strcmp(bn, "real")) {
        return FLOAT4OID;
    }
    if (!strcmp(bn, "float8") || !strcmp(bn, "double precision") || !strcmp(bn, "float")) {
        return FLOAT8OID;
    }

    // binary
    if (!strcmp(bn, "bytea")) {
        return BYTEAOID;
    }

    // date/time types
    if (!strcmp(bn, "date")) {
        return DATEOID;
    }
    if (!strcmp(bn, "time") || !strcmp(bn, "time without time zone")) {
        return TIMEOID;
    }
    if (!strcmp(bn, "timetz") || !strcmp(bn, "time with time zone")) {
        return TIMETZOID;
    }
    if (!strcmp(bn, "timestamp") || !strcmp(bn, "timestamp without time zone")) {
        return TIMESTAMPOID;
    }
    if (!strcmp(bn, "timestamptz") || !strcmp(bn, "timestamp with time zone")) {
        return TIMESTAMPTZOID;
    }
    if (!strcmp(bn, "interval")) {
        return INTERVALOID;
    }

    // bit types
    if (!strcmp(bn, "bit")) {
        return BITOID;
    }
    if (!strcmp(bn, "varbit") || !strcmp(bn, "bit varying")) {
        return VARBITOID;
    }

    // network types
    if (!strcmp(bn, "macaddr")) {
        return MACADDROID;
    }
    if (!strcmp(bn, "inet")) {
        return INETOID;
    }
    if (!strcmp(bn, "cidr")) {
        return CIDROID;
    }

    // oid
    if (!strcmp(bn, "oid")) {
        return OIDOID;
    }

    // json types
    if (!strcmp(bn, "json")) {
        return JSONOID;
    }
    if (!strcmp(bn, "jsonb")) {
        return JSONBOID;
    }

    // uuid
    if (!strcmp(bn, "uuid")) {
        return UUIDOID;
    }

    // xml
    if (!strcmp(bn, "xml")) {
        return XMLOID;
    }

    // geometric types
    if (!strcmp(bn, "point")) {
        return POINTOID;
    }
    if (!strcmp(bn, "lseg")) {
        return LSEGOID;
    }
    if (!strcmp(bn, "path")) {
        return PATHOID;
    }
    if (!strcmp(bn, "box")) {
        return BOXOID;
    }
    if (!strcmp(bn, "polygon")) {
        return POLYGONOID;
    }
    if (!strcmp(bn, "circle")) {
        return CIRCLEOID;
    }
    if (!strcmp(bn, "line")) {
        return LINEOID;
    }

    // money
    if (!strcmp(bn, "money")) {
        return CASHOID;
    }

    // check per-connection extension types (pgvector, etc.)
    if (conn) {
        Oid ext_oid = conn->resolveExtensionTypeName(bn);
        if (ext_oid) {
            return ext_oid;
        }
    }

    xsink->raiseException("DBI:PGSQL:BIND-ERROR",
        "unknown PostgreSQL type name '%s'", type_name);
    return (Oid)-1;
}

//! Returns the appropriate date format string for a PostgreSQL type OID
static const char* get_pg_date_format(Oid base_oid) {
    switch (base_oid) {
        case TIMEOID:
            return "HH:mm:SS.xx";
        case TIMETZOID:
            return "HH:mm:SS.xxZ";
        case DATEOID:
            return "YYYY-MM-DD";
        default:
            // TIMESTAMPOID, TIMESTAMPTZOID, INTERVALOID, and anything else: use ISO 8601
            return "IF";
    }
}

//! raises DBI:PGSQL:BIND-ERROR and returns -1 if a value of \a size bytes is too large to send
/** libpq keeps the length of a value in an int, also for a text value, whose length it takes itself; the server takes
    no value larger than QPG_MAX_FIELD_SIZE
*/
static int qpg_check_value_size(size_t size, ExceptionSink* xsink) {
    if (size > QPG_MAX_FIELD_SIZE) {
        xsink->raiseException("DBI:PGSQL:BIND-ERROR", "a value of %zu bytes is too large to bind: PostgreSQL takes at "
            "most %zu bytes for a value", size, QPG_MAX_FIELD_SIZE);
        return -1;
    }
    return 0;
}

//! raises DBI:PGSQL:BIND-ERROR and returns -1 if a text value of \a size bytes cannot be sent
/** a value in the text format ends at its first zero byte, and PostgreSQL cannot store a zero byte in a text value
*/
static int qpg_check_text_value(const char* str, size_t size, ExceptionSink* xsink) {
    if (qpg_check_value_size(size, xsink)) {
        return -1;
    }
    const char* zero = static_cast<const char*>(memchr(str, '\0', size));
    if (zero) {
        xsink->raiseException("DBI:PGSQL:BIND-ERROR", "a text value of %zu bytes has a zero byte at offset %zu: "
            "PostgreSQL cannot store a zero byte in a text value", size, static_cast<size_t>(zero - str));
        return -1;
    }
    return 0;
}

//! Returns the text of a scalar value bound with an explicit PostgreSQL type, in the connection's encoding
/** A date/time value is formatted for the type like an element of a typed array (see get_pg_date_format()), as the
    server does not accept the default string conversion of a date/time value; a \c DATE therefore receives the
    calendar date of the value in its own time zone

    @param val the value to bind; must not be NULL or NOTHING
    @param type the type OID the value is bound with
    @param enc the connection's character encoding
    @param len the length of the text in bytes, set on success
    @param xsink exception sink for error reporting

    @return the text in a buffer allocated with malloc(), or nullptr when the conversion failed and an exception is
    present in \a xsink
*/
static char* qpg_typed_scalar_text(QoreValue val, Oid type, const QoreEncoding* enc, int& len,
        ExceptionSink* xsink) {
    if (val.getType() == NT_DATE) {
        QoreString datestr;
        val.get<const DateTimeNode>()->format(datestr, get_pg_date_format(type));
        // a formatted date/time value is ASCII text, which every server encoding accepts as is
        len = static_cast<int>(datestr.strlen());
        return qpg_copy_string_buffer(&datestr);
    }

    QoreStringValueHelper str(val);
    TempEncodingHelper tmp(*str, enc, xsink);
    if (!tmp) {
        return nullptr;
    }
    if (qpg_check_text_value(tmp->c_str(), tmp->strlen(), xsink)) {
        return nullptr;
    }
    len = static_cast<int>(tmp->strlen());
    return qpg_copy_string_buffer(*tmp);
}

namespace {
//! the context of a text-format array literal
struct qpg_text_array {
    bool is_vector_array;
    const char* date_fmt;
    const QoreEncoding* enc;
    int ndim = 0;
    int dim[MAXDIM];
    //! what the elements of each dimension are: not seen yet, lists or values (see QorePGBindArray)
    enum : unsigned char { LK_NONE = 0, LK_LIST, LK_VALUE };
    unsigned char level_kind[MAXDIM] = {};
    //! the number of elements that are values
    size_t values = 0;
};
}

//! returns true if \a elem is a dimension of the array rather than a value
static bool qpg_text_array_is_list(const qpg_text_array& ta, QoreValue elem) {
    // a list is the value of an element of a vector/halfvec array
    return elem.getType() == NT_LIST && !ta.is_vector_array;
}

//! checks that the array is rectangular, with the rules of QorePGBindArray::process_list(), and counts its dimensions
static int qpg_text_array_shape(qpg_text_array& ta, const QoreListNode* l, int current, ExceptionSink* xsink) {
    if (current >= MAXDIM) {
        xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "array exceeds maximum number of dimensions (%d)", MAXDIM);
        return -1;
    }
    if (current == ta.ndim) {
        ta.dim[current] = static_cast<int>(l->size());
        ++ta.ndim;
    }
    ConstListIterator li(l);
    while (li.next()) {
        QoreValue elem = li.getValue().resolveIndirect();
        bool sub = qpg_text_array_is_list(ta, elem);
        if (!ta.level_kind[current]) {
            ta.level_kind[current] = sub ? qpg_text_array::LK_LIST : qpg_text_array::LK_VALUE;
        } else if ((ta.level_kind[current] == qpg_text_array::LK_LIST) != sub) {
            xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "a multi-dimensional array must have lists of the same "
                "size at each level: dimension %d has %s and %s", current + 1, sub ? "a value" : "a list",
                sub ? "a list" : "a value");
            return -1;
        }
        if (!sub) {
            ++ta.values;
            continue;
        }
        const QoreListNode* sl = elem.get<const QoreListNode>();
        if (current + 1 < ta.ndim && static_cast<int>(sl->size()) != ta.dim[current + 1]) {
            xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "a multi-dimensional array must have lists of the same "
                "size at each level: dimension %d has lists of %d and %d elements", current + 2, ta.dim[current + 1],
                static_cast<int>(sl->size()));
            return -1;
        }
        if (qpg_text_array_shape(ta, sl, current + 1, xsink)) {
            return -1;
        }
    }
    return 0;
}

//! appends the characters of \a s with backslash escaping of double quotes and backslashes
static void qpg_text_array_escape(QoreString& result, const char* s) {
    while (*s) {
        if (*s == '"' || *s == '\\') {
            result.concat('\\');
        }
        result.concat(*s);
        ++s;
    }
}

//! appends one element value of a text-format array literal
static int qpg_text_array_value(const qpg_text_array& ta, QoreString& result, QoreValue elem, ExceptionSink* xsink) {
    if (elem.isNullOrNothing()) {
        result.concat("NULL");
        return 0;
    }
    result.concat('"');
    if (ta.is_vector_array && elem.getType() == NT_LIST) {
        // vector/halfvec element: format as [v1,v2,...] with escaping
        std::unique_ptr<QoreString> vec_str(qpg_vector_to_text(elem.get<const QoreListNode>()));
        qpg_text_array_escape(result, vec_str->c_str());
    } else if (elem.getType() == NT_DATE) {
        // use type-appropriate format for date/time values so PostgreSQL can parse them
        QoreString datestr;
        elem.get<const DateTimeNode>()->format(datestr, ta.date_fmt);
        result.concat(datestr.c_str());
    } else if (elem.getType() == NT_FLOAT) {
        // use 17 significant digits for exact IEEE 754 double round-tripping
        QoreString fstr;
        fstr.sprintf("%.17g", elem.getAsFloat());
        result.concat(fstr.c_str());
    } else if (elem.getType() == NT_BINARY) {
        // convert binary to PostgreSQL hex format: \x followed by hex bytes
        const BinaryNode* b = elem.get<const BinaryNode>();
        result.concat("\\\\x");
        const unsigned char* data = (const unsigned char*)b->getPtr();
        for (size_t i = 0; i < b->size(); ++i) {
            result.sprintf("%02x", data[i]);
        }
    } else {
        QoreStringValueHelper str(elem);
        TempEncodingHelper tmp(*str, ta.enc, xsink);
        if (!tmp || qpg_check_text_value(tmp->c_str(), tmp->strlen(), xsink)) {
            return -1;
        }
        qpg_text_array_escape(result, tmp->c_str());
    }
    result.concat('"');
    return 0;
}

//! appends a list of the array as {e1,e2,...}, its lists as the arrays of the next dimension
static int qpg_text_array_list(const qpg_text_array& ta, QoreString& result, const QoreListNode* l,
        ExceptionSink* xsink) {
    result.concat('{');
    ConstListIterator li(l);
    while (li.next()) {
        if (!li.first()) {
            result.concat(',');
        }
        // an element may be stored as a weak or opaque reference, as in QorePgsqlStatement::add()
        QoreValue elem = li.getValue().resolveIndirect();
        if (qpg_text_array_is_list(ta, elem)) {
            if (qpg_text_array_list(ta, result, elem.get<const QoreListNode>(), xsink)) {
                return -1;
            }
        } else if (qpg_text_array_value(ta, result, elem, xsink)) {
            return -1;
        }
    }
    result.concat('}');
    return 0;
}

//! Builds a PostgreSQL text-format array literal from a Qore list
/** Converts a Qore list to the PostgreSQL text array literal format: {val1,val2,...}
    NULL/NOTHING values become unquoted NULL; all other values are quoted with
    backslash and double-quote escaping.

    @param l the list of values to convert
    @param base_oid the base type OID for date/time formatting
    @param enc the character encoding for string conversion
    @param conn the connection context for resolving extension types
    @param xsink exception sink for error reporting
    @return a new QoreString containing the text array literal, or nullptr on error
*/
static QoreString* build_text_array_literal(const QoreListNode* l, Oid base_oid, const QoreEncoding* enc,
        QorePGConnection* conn, ExceptionSink* xsink) {
    qpg_text_array ta;
    // check if this is a vector/halfvec array (elements are lists of floats)
    ta.is_vector_array = conn && (base_oid == conn->getVectorOid() || base_oid == conn->getHalfvecOid());
    ta.date_fmt = get_pg_date_format(base_oid);
    ta.enc = enc;

    // a list of lists is an array of all of its dimensions, which must be rectangular, as in the binary form
    if (qpg_text_array_shape(ta, l, 0, xsink)) {
        return nullptr;
    }
    std::unique_ptr<QoreString> result(new QoreString);
    // an array without a value (every list of a dimension is empty) is an empty array
    if (!ta.values) {
        result->concat("{}");
        return result.release();
    }
    if (qpg_text_array_list(ta, *result, l, xsink)) {
        return nullptr;
    }
    return result.release();
}

int QorePgsqlStatement::add(QoreValue v_arg, ExceptionSink *xsink) {
    // The bind arguments arrive as elements of a list, and a member assigned with the weak
    // reference operator ":=" or the opaque reference operator "@=" is stored as the
    // reference itself, so reading the list yields that rather than its target.  Resolve it
    // before dispatching on the type, or the value binds as the wrong type or not at all.
    QoreValue v = v_arg.resolveIndirect();
    parambuf* pb = new parambuf();
    parambuf_list.push_back(pb);

    //printd(5, "QorePgsqlStatement::add() this: %p nparams: %d, v: %s\n", this, nParams, v.getFullTypeName());
    if (nParams == allocated) {
        if (!allocated)
            allocated = 5;
        else
            allocated <<= 1;
        paramTypes   = (Oid*)realloc(paramTypes,    sizeof(Oid) * allocated);
        paramValues  = (char**)realloc(paramValues, sizeof(char*) * allocated);
        paramLengths = (int*)realloc(paramLengths,  sizeof(int) * allocated);
        paramFormats = (int*)realloc(paramFormats,  sizeof(int) * allocated);
        paramArray   = (int*)realloc(paramArray,    sizeof(int) * allocated);
        //printd(5, "allocated: %d, nparams: %d\n", allocated, nParams);
    }

    paramArray[nParams] = 0;
    paramFormats[nParams] = 1;
    // reset() reads the type also when an error is raised before it is known
    paramTypes[nParams] = 0;
    paramValues[nParams] = 0;

    if (v.isNullOrNothing()) {
        ++nParams;
        return 0;
    }

    qore_type_t ntype = v.getType();
    if (ntype == NT_INT) {
        int64 i = v.getAsBigInt();
        if (i <= 32767 && i > -32768) {
            //printd(5, "i2: %d\n", (int)b->val);
            paramTypes[nParams]   = INT2OID;
            pb->assign((short)i);
            paramValues[nParams]  = (char*)&pb->i2;
            paramLengths[nParams] = sizeof(short);
        } else if (i <= 2147483647 && i >= -2147483647) {
            //printd(5, "i4: %d (%d, %d)\n", (int)b->val, sizeof(uint32_t), sizeof(int));
            paramTypes[nParams]   = INT4OID;
            pb->assign((int)i);
            //pb->i4 = htonl((int)b->val);
            paramValues[nParams]  = (char*)&pb->i4;
            paramLengths[nParams] = sizeof(int);
        } else {
            //printd(5, "i8: %lld\n", b->val);
            paramTypes[nParams]   = INT8OID;
            pb->assign(i);
            paramValues[nParams]  = (char*)&pb->i8;
            paramLengths[nParams] = sizeof(int64);
        }
        ++nParams;
        return 0;
    }

    if (ntype == NT_FLOAT) {
        paramTypes[nParams]   = FLOAT8OID;
        pb->assign(v.getAsFloat());
        paramValues[nParams]  = (char*)&pb->f8;
        paramLengths[nParams] = sizeof(double);

        ++nParams;
        return 0;
    }

    if (ntype == NT_NUMBER) {
        paramTypes[nParams]   = NUMERICOID;
        // create output numeric buffer structure
        pb->num = new qore_pg_numeric_out(v.get<const QoreNumberNode>());
        paramValues[nParams]  = (char*)pb->num->getData();
        paramLengths[nParams] = pb->num->getSize();

        ++nParams;
        return 0;
    }

    if (ntype == NT_STRING) {
        QoreStringValueHelper str(v);
        paramTypes[nParams] = TEXTOID;
        pb->str = NULL;
        TempEncodingHelper tmp(*str, enc, xsink);
        if (!tmp)
            return -1;
        if (qpg_check_text_value(tmp->c_str(), tmp->strlen(), xsink)) {
            return -1;
        }

        paramLengths[nParams] = static_cast<int>(tmp->strlen());
        pb->str = qpg_copy_string_buffer(*tmp);
        paramValues[nParams] = pb->str;
        paramFormats[nParams] = 0;

        ++nParams;
        return 0;
    }

    if (ntype == NT_BOOLEAN) {
        paramTypes[nParams]   = BOOLOID;
        pb->b = v.getAsBool();
        paramValues[nParams]  = (char*)&pb->b;
        paramLengths[nParams] = sizeof(bool);

        ++nParams;
        return 0;
    }

    if (ntype == NT_DATE) {
        const DateTimeNode* d = v.get<const DateTimeNode>();
        if (d->isRelative()) {
            paramTypes[nParams] = INTERVALOID;

            int day_seconds;
            if (conn->has_interval_day()) {
                pb->iv.rest.with_day.month = htonl(d->getMonth());
                pb->iv.rest.with_day.day   = htonl(d->getDay());
                day_seconds = 0;
            } else {
                pb->iv.rest.month = htonl(d->getMonth());
                day_seconds = d->getDay() * 3600 * 24;
            }

            if (conn->has_integer_datetimes()) {
                pb->iv.time.i = i8MSB((((int64)d->getYear() * 365 * 24 * 3600) + (int64)d->getHour() * 3600 + (int64)d->getMinute() * 60 + (int64)d->getSecond() + day_seconds) * 1000000 + (int64)d->getMicrosecond());
                //printd(5, "binding interval %lld\n", MSBi8(pb->iv.time.i));
            } else
                pb->iv.time.f = f8MSB((double)((d->getYear() * 365 * 24 * 3600) + d->getHour() * 3600 + d->getMinute() * 60 + d->getSecond() + day_seconds) + (double)d->getMicrosecond() / 1000000.0);

            paramValues[nParams] = (char*)&pb->iv;
            paramLengths[nParams] = conn->has_interval_day() ? 16 : 12;
        } else {
            paramTypes[nParams] = TIMESTAMPTZOID;

            if (conn->has_integer_datetimes()) {
                // get number of seconds offset from jan 1 2000 then make it microseconds and add ms
                int64 val = (d->getEpochSecondsUTC() - PGSQL_EPOCH_OFFSET) * 1000000 + d->getMicrosecond();
                //printd(5, "timestamp int64 time: %lld\n", val);
                pb->assign(val);
                paramValues[nParams] = (char*)&pb->i8;
                paramLengths[nParams] = sizeof(int64);
            } else {
                double val = (double)((double)d->getEpochSecondsUTC() - PGSQL_EPOCH_OFFSET) + (double)(d->getMicrosecond() / 1000000.0);
                //printd(5, "timestamp double time: %9g\n", val);
                pb->assign(val);
                paramValues[nParams] = (char*)&pb->f8;
                paramLengths[nParams] = sizeof(double);
            }
        }
        ++nParams;
        //printd(5, "QorePgsqlStatement::add() this: %p nParams: %d\n", this, nParams);
        return 0;
    }

    if (ntype == NT_BINARY) {
        const BinaryNode* b = v.get<const BinaryNode>();
        if (qpg_check_value_size(b->size(), xsink)) {
            return -1;
        }
        paramTypes[nParams] = BYTEAOID;
        paramValues[nParams] = (char*)b->getPtr();
        paramLengths[nParams] = static_cast<int>(b->size());

        ++nParams;
        return 0;
    }

    if (ntype == NT_LIST) {
        const QoreListNode* l = v.get<const QoreListNode>();
        if (l->empty()) {
            paramTypes[nParams] = 0;
            paramValues[nParams] = 0;
            ++nParams;
            // validate array size consistency
            if (array_size == -1) {
                array_size = 0;
            } else if (array_size != 0) {
                xsink->raiseException("DBI:PGSQL:ARRAY-BIND-ERROR", "array bind size mismatch: "
                    "expected %d elements, but got an empty list", array_size);
                return -1;
            }
            return 0;
        }
        std::unique_ptr<QorePGBindArray> ba(new QorePGBindArray(conn));
        if (ba->create_data(l, 0, enc, xsink)) {
            return -1;
        }
        // validate array size consistency; a list whose lists are all empty is bound as NULL and counts as an empty
        // list does
        int lsize = ba->isEmpty() ? 0 : (int)l->size();
        if (array_size == -1) {
            array_size = lsize;
        } else if (array_size != lsize) {
            if (!lsize) {
                xsink->raiseException("DBI:PGSQL:ARRAY-BIND-ERROR", "array bind size mismatch: "
                    "expected %d elements, but got an empty list", array_size);
            } else {
                xsink->raiseException("DBI:PGSQL:ARRAY-BIND-ERROR", "array bind size mismatch: "
                    "expected %d elements, but got %d", array_size, lsize);
            }
            return -1;
        }
        if (ba->isEmpty()) {
            // every list of a dimension is empty: bound as NULL, as an empty list is
            ++nParams;
            return 0;
        }
        paramArray[nParams] = 1;
        paramTypes[nParams] = ba->getArrayOid();
        paramLengths[nParams] = ba->getSize();
        pb->ptr = ba->getHeader();
        paramValues[nParams] = (char*)pb->ptr;
        paramFormats[nParams] = ba->getFormat();
        ++nParams;
        return 0;
    }

    if (ntype == NT_HASH) {
        const QoreHashNode* vh = v.get<const QoreHashNode>();
        // first see if it should be an array bind
        if (vh->existsKey("^pgarray^")) {
            QoreValue t = vh->getKeyValue("^value^");
            switch (t.getType()) {
                case NT_NOTHING:
                    paramTypes[nParams] = 0;
                    paramValues[nParams] = 0;
                    break;

                case NT_LIST: {
                    const QoreListNode* l = t.get<const QoreListNode>();
                    if (l->empty()) {
                        // No element OID to infer. Let the SQL context type the empty array literal.
                        static char empty_array[] = "{}";
                        paramTypes[nParams] = 0;
                        paramValues[nParams] = empty_array;
                        paramLengths[nParams] = sizeof(empty_array) - 1;
                        paramFormats[nParams] = 0;
                        break;
                    }
                    std::unique_ptr<QorePGBindArray> ba(new QorePGBindArray(conn));
                    if (ba->create_data(l, 0, enc, xsink))
                        return -1;
                    if (ba->isEmpty()) {
                        // every list of a dimension is empty: an empty array, as for an empty list
                        static char empty_inner_array[] = "{}";
                        paramTypes[nParams] = 0;
                        paramValues[nParams] = empty_inner_array;
                        paramLengths[nParams] = sizeof(empty_inner_array) - 1;
                        paramFormats[nParams] = 0;
                        break;
                    }

                    paramArray[nParams] = 1;
                    paramTypes[nParams] = ba->getArrayOid();
                    paramLengths[nParams] = ba->getSize();
                    pb->ptr = ba->getHeader();
                    paramValues[nParams] = (char*)pb->ptr;
                    paramFormats[nParams] = ba->getFormat();
                    //printd(5, "QorePgsqlStatement::add() array size: %d, arrayoid: %d, data: %p\n", ba->getSize(), ba->getArrayOid(), pb->ptr);
                    break;
                }

                default:
                    paramTypes[nParams] = 0;
                    paramValues[nParams] = 0;
                    xsink->raiseException("DBI:PGSQL:EXEC-EXCEPTION", "expecting type 'list' for array bind; for "
                        "type '%s' instead; use pgsql_bind_array() to bind array values with this driver",
                        t.getTypeName());
                    ++nParams;
                    return -1;
            }

            nParams++;
            return 0;
        }

        // check for ^pgtype^ key: accepts integer OID or string type name
        QoreValue pgtype_val = vh->getKeyValue("^pgtype^");
        if (pgtype_val.isNothing()) {
            xsink->raiseException("DBI:PGSQL:BIND-ERROR", "missing '^pgtype^' value in bind hash");
            ++nParams;
            return -1;
        }

        if (pgtype_val.getType() == NT_STRING) {
            // string type name: resolve to OID, supports array types like "bit(8)[]"
            QoreStringValueHelper type_name(pgtype_val);
            bool is_array = false;
            Oid base_oid = resolve_pg_type_name(type_name->c_str(), is_array, conn, xsink);
            if (*xsink) {
                ++nParams;
                return -1;
            }

            QoreValue val = vh->getKeyValue("^value^");

            if (is_array) {
                // typed array binding
                if (val.isNullOrNothing()) {
                    paramTypes[nParams] = 0;
                    paramValues[nParams] = 0;
	                } else if (val.getType() != NT_LIST) {
	                    xsink->raiseException("DBI:PGSQL:BIND-ERROR",
	                        "'^pgtype^' specifies array type '%s' but '^value^' is type '%s', expecting list",
	                        type_name->c_str(), val.getTypeName());
                    ++nParams;
                    return -1;
                } else {
                    // look up array OID from base OID
                    Oid array_oid = 0;
                    qore_pg_array_type_map_t::const_iterator ai = array_type_map.find(base_oid);
                    if (ai != array_type_map.end()) {
                        array_oid = ai->second;
                    } else if (conn) {
                        array_oid = conn->getExtensionArrayOid(base_oid);
                    }
	                    if (!array_oid) {
	                        xsink->raiseException("DBI:PGSQL:BIND-ERROR",
	                            "cannot find array OID for base type '%s' (OID %d)",
	                            type_name->c_str(), (int)base_oid);
                        ++nParams;
                        return -1;
                    }

                    // build text array literal: {val1,val2,...}
                    const QoreListNode* l = val.get<const QoreListNode>();
                    std::unique_ptr<QoreString> array_str(build_text_array_literal(l, base_oid, enc,
                        conn, xsink));
                    if (*xsink || qpg_check_text_value(array_str->c_str(), array_str->strlen(), xsink)) {
                        ++nParams;
                        return -1;
                    }

                    // validate array size consistency; an array without a value ("{}") has no size to compare, as with
                    // pgsql_bind_array()
                    if (strcmp(array_str->c_str(), "{}")) {
                        int lsize = (int)l->size();
                        if (array_size == -1) {
                            array_size = lsize;
                        } else if (array_size != lsize) {
                            xsink->raiseException("DBI:PGSQL:ARRAY-BIND-ERROR",
                                "array bind size mismatch: expected %d elements, but got %d",
                                array_size, lsize);
                            ++nParams;
                            return -1;
                        }
                    }

                    paramArray[nParams] = 1;
                    paramTypes[nParams] = array_oid;
                    paramLengths[nParams] = static_cast<int>(array_str->strlen());
                    pb->str = array_str->giveBuffer();
                    paramValues[nParams] = pb->str;
                }
                paramFormats[nParams] = 0;  // text format
                ++nParams;
                return 0;
            } else {
                // typed scalar binding
                if (val.isNullOrNothing()) {
                    paramTypes[nParams] = 0;
                    paramValues[nParams] = 0;
                } else if (val.getType() == NT_LIST && conn
                        && (base_oid == conn->getVectorOid()
                            || base_oid == conn->getHalfvecOid())) {
                    // vector/halfvec type: convert list to "[1.5,2.3,...]" text format
                    paramTypes[nParams] = base_oid;
                    std::unique_ptr<QoreString> vec_str(qpg_vector_to_text(val.get<const QoreListNode>()));
                    if (qpg_check_text_value(vec_str->c_str(), vec_str->strlen(), xsink)) {
                        paramValues[nParams] = 0;
                        ++nParams;
                        return -1;
                    }
                    paramLengths[nParams] = static_cast<int>(vec_str->strlen());
                    pb->str = vec_str->giveBuffer();
                    paramValues[nParams] = pb->str;
                } else if (base_oid == CASHOID && qpg_is_money_number(val)) {
                    return addMoney(val, pb, xsink);
                } else {
                    paramTypes[nParams] = base_oid;
                    int len;
                    pb->str = qpg_typed_scalar_text(val, base_oid, enc, len, xsink);
                    if (!pb->str) {
                        paramValues[nParams] = 0;
                        ++nParams;
                        return -1;
                    }
                    paramLengths[nParams] = len;
                    paramValues[nParams] = pb->str;
                }
                paramFormats[nParams] = 0;  // text format
                ++nParams;
                return 0;
            }
        }

        if (pgtype_val.getType() != NT_INT) {
            xsink->raiseException("DBI:PGSQL:BIND-ERROR",
                "'^pgtype^' key contains '%s' value, expecting integer or string",
                pgtype_val.getTypeName());
            ++nParams;
            return -1;
        }

        // existing integer OID path
        Oid type = (Oid)pgtype_val.getAsBigInt();
        QoreValue t = vh->getKeyValue("^value^");
        if (t.isNullOrNothing()) {
            paramTypes[nParams] = 0;
            paramValues[nParams] = 0;
        } else if (type == CASHOID && qpg_is_money_number(t)) {
            return addMoney(t, pb, xsink);
        } else {
            paramTypes[nParams] = type;

            int len;
            pb->str = qpg_typed_scalar_text(t, type, enc, len, xsink);
            if (!pb->str) {
                paramValues[nParams] = 0;
                ++nParams;
                return -1;
            }
            paramLengths[nParams] = len;
            paramValues[nParams] = pb->str;
        }
        paramFormats[nParams] = 0;

        ++nParams;
        return 0;
    }

    paramTypes[nParams] = 0;
    paramValues[nParams] = 0;
    xsink->raiseException("DBI:PGSQL:EXEC-EXCEPTION", "don't know how to bind type '%s'", v.getTypeName());

    nParams++;
    return -1;
}

QorePGBindArray::QorePGBindArray(QorePGConnection* r_conn) : ndim(0), size(0), allocated(0),
        ptr(NULL), hdr(NULL), type(-1), oid(0), arrayoid(0), format(1), conn(r_conn) {
}

QorePGBindArray::~QorePGBindArray() {
    if (hdr)
        free(hdr);
}

int QorePGBindArray::getOid() const {
    return oid;
}

int QorePGBindArray::getArrayOid() const {
    return arrayoid;
}

int QorePGBindArray::getSize() const {
    // check_size() keeps the size within QPG_MAX_FIELD_SIZE
    return static_cast<int>(size);
}

qore_pg_array_header *QorePGBindArray::getHeader() {
    qore_pg_array_header *rv = hdr;
    hdr = NULL;
    return rv;
}

int QorePGBindArray::check_type(QoreValue n, ExceptionSink *xsink) {
    // skip null types - NULLs are supported in arrays on modern PostgreSQL
    if (n.isNullOrNothing()) {
        return 0;
    }
    qore_type_t t = n.getType();
    if (type == -1) {
        type = t;
        // check that type is supported
        if (type == NT_INT) {
            arrayoid = QPGT_INT8ARRAYOID;
            oid = INT8OID;
            return 0;
        }

        if (type == NT_FLOAT) {
            arrayoid = QPGT_FLOAT8ARRAYOID;
            oid = FLOAT8OID;
            return 0;
        }

        if (type == NT_BOOLEAN) {
            arrayoid = QPGT_BOOLARRAYOID;
            oid = BOOLOID;
            return 0;
        }

        if (type == NT_STRING) {
            arrayoid = QPGT_TEXTARRAYOID;
            oid = TEXTOID;
            //format = 0;
            return 0;
        }

        if (type == NT_DATE) {
            const DateTimeNode* date = n.get<const DateTimeNode>();
            if (date->isRelative()) {
                arrayoid = QPGT_INTERVALARRAYOID;
                oid = INTERVALOID;
            }
            else {
                arrayoid = QPGT_TIMESTAMPTZARRAYOID;
                oid = TIMESTAMPTZOID;
            }
            return 0;
        }

        if (type == NT_NUMBER) {
            arrayoid = QPGT_NUMERICARRAYOID;
            oid = NUMERICOID;
            return 0;
        }

        if (type == NT_BINARY) {
            arrayoid = QPGT_BYTEAARRAYOID;
            oid = BYTEAOID;
            return 0;
        }

        /*
        if (type == NT_HASH) {
            format = 0;
            oid = check_hash_type(n->valx.hash, xsink);
            if (oid < 0)
                return -1;
            qore_pg_array_type_map_t::const_iterator i = QorePgsqlStatement::array_type_map.find(oid);
            if (i == QorePgsqlStatement::array_type_map.end()) {
                xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "don't know how to bind arrays of typeid %d", oid);
                return -1;
            }
            arrayoid = i->second;
            return 0;
        }
        */

        xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "don't know how to bind arrays of type '%s'", n.getTypeName());
        return -1;
    }

    if (t != type) {
        xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "array elements must be all of the same type for binding");
        return -1;
    }

    if (type == NT_DATE) {
        const DateTimeNode* date = n.get<const DateTimeNode>();
        if (date) {
            if (date->isRelative() && (oid == TIMESTAMPOID || oid == TIMESTAMPTZOID)) {
                xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "array type was set to TIMESTAMP or TIMESTAMPTZ, but a relative date/time is present in the list");
                return -1;
            }
            if (date->isAbsolute() && (oid == INTERVALOID)) {
                xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "array type was set to INTERVAL, but an absolute date/time is present in the list");
                return -1;
            }
        }
    }
    return 0;
}

int QorePGBindArray::check_oid(const QoreHashNode* h, ExceptionSink *xsink) {
    int o = check_hash_type(h, xsink);
    if (o < 0)
        return -1;

    if (!oid)
        oid = o;
    else if (o != oid) {
        xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "array elements must be all of the same type for binding");
        return -1;
    }
    return 0;
}

int QorePGBindArray::new_dimension(const QoreListNode* l, int current, ExceptionSink *xsink) {
    if (current >= MAXDIM) {
        xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "array exceeds maximum number of dimensions (%d)", MAXDIM);
        return -1;
    }
    ndim++;
    dim[current] = static_cast<int>(l->size());
    return 0;
}

int QorePGBindArray::create_data(const QoreListNode* l, int current, const QoreEncoding* enc, ExceptionSink *xsink) {
    if (new_dimension(l, current, xsink))
        return -1;
    if (process_list(l, current, enc, xsink))
        return -1;
    if (!oid) {
        // all-NULL array: default to TEXT type so the array can still be bound
        oid = TEXTOID;
        arrayoid = QPGT_TEXTARRAYOID;
    }
    // the header is written with the first element, before the type is known when the array starts with NULL
    // elements: the type of the array is written now that all of its elements are known
    if (hdr) {
        hdr->oid = htonl(oid);
    }
    return 0;
}

int QorePGBindArray::check_size(int64 len, ExceptionSink* xsink) {
    assert(len >= -1);
    bool init = !allocated;
    // the header comes before the first element
    size_t used = init ? (12 + 8 * ndim) : size;
    // an element is its length (4 bytes) and its bytes; the sizes are compared before they are added, so that no
    // sum exceeds the limit
    if (len > static_cast<int64>(QPG_MAX_FIELD_SIZE) || used + 4 > QPG_MAX_FIELD_SIZE
        || (len > 0 && static_cast<size_t>(len) > QPG_MAX_FIELD_SIZE - used - 4)) {
        xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "the array is too large to bind: its binary form takes more "
            "than %zu bytes, the most that PostgreSQL takes for a value", QPG_MAX_FIELD_SIZE);
        return -1;
    }
    size_t space = (len == -1 ? 4 : static_cast<size_t>(len) + 4);
    if (allocated < (used + space)) {
        size = used;
        // grow by a third more than needed, within the limit
        size_t grow = size + space + (allocated / 3);
        if (grow > QPG_MAX_FIELD_SIZE) {
            grow = QPG_MAX_FIELD_SIZE;
        }
        qore_pg_array_header* nhdr = static_cast<qore_pg_array_header*>(realloc(hdr, grow));
        if (!nhdr) {
            // the old block stays in hdr and is freed by the destructor
            xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "cannot allocate %zu bytes to bind an array", grow);
            return -1;
        }
        hdr = nhdr;
        allocated = grow;
        // setup header
        //printd(5, "check_size(len: %d) ndim: %d, allocated: %d, offset: %d hdr: %p\n", len, ndim, allocated, 12 + 8 * ndim, hdr);
        if (init) {
            hdr->ndim  = htonl(ndim);
            hdr->flags = 0; // htonl(0);
            hdr->oid   = htonl(oid);
            for (int i = 0; i < ndim; i++) {
                //printd(5, "this: %p initializing header addr: %p (offset: %d) ndim: %d, oid: %d, dim[%d]: %d, lBound[%d]=1\n",
                //       this, &hdr->info[i].dim, (char*)&hdr->info[i].dim - (char*)hdr, ndim, oid, i, dim[i], i);
                hdr->info[i].dim = htonl(dim[i]);
                hdr->info[i].lBound = htonl(1);
            }
        }
        ptr = (char*)hdr + size;
    }
    //printd(5, "check_size(len: %d) space: %d ndim: %d, allocated: %d, size: %d (%d) offset: %d hdr: %p ptr: %p\n", len, space, ndim, allocated, size, ptr-(char*)hdr, 12 + 8 * ndim, hdr, ptr);
    int* length = (int*)ptr;
    *length = htonl(static_cast<int>(len));
    ptr += 4;
    size += space;
    return 0;
}

int QorePGBindArray::bind(QoreValue n, const QoreEncoding* enc, ExceptionSink* xsink) {
    // bind a NULL for NOTHING or NULL
    if (n.isNullOrNothing()) {
        if (check_size(-1, xsink)) {
            return -1;
        }
        return 0;
    }

    if (type == NT_INT) {
        if (check_size(8, xsink)) {
            return -1;
        }
        int64* i8 = (int64*)ptr;
        *i8 = i8MSB(n.getAsBigInt());
        ptr += 8;
        return 0;
    }

    if (type == NT_FLOAT) {
        if (check_size(8, xsink)) {
            return -1;
        }
        double *f8 = (double *)ptr;
        *f8 = f8MSB(n.getAsFloat());
        ptr += 8;
        return 0;
    }

    if (type == NT_BOOLEAN) {
        if (check_size(sizeof(bool), xsink)) {
            return -1;
        }
        bool *b = (bool *)ptr;
        *b = n.getAsBool();
        ptr += sizeof(bool);
        return 0;
    }

    if (type == NT_NUMBER) {
        qore_pg_numeric_out num(n.get<const QoreNumberNode>());
        int len = num.getSize();
        if (check_size(len, xsink)) {
            return -1;
        }
        memcpy(ptr, num.getData(), len);
        ptr += len;
        return 0;
    }

    if (type == NT_STRING) {
        QoreStringValueHelper str(n);
        TempEncodingHelper tmp(*str, enc, xsink);
        if (!tmp)
            return -1;
        // the length is checked with the size of the array in check_size()
        if (memchr(tmp->c_str(), '\0', tmp->strlen())) {
            xsink->raiseException("DBI:PGSQL:BIND-ERROR", "a text value of %zu bytes in an array has a zero byte: "
                "PostgreSQL cannot store a zero byte in a text value", tmp->strlen());
            return -1;
        }

        size_t len = tmp->strlen();
        if (check_size(len, xsink)) {
            return -1;
        }
        memcpy(ptr, tmp->c_str(), len);
        ptr += len;
        return 0;
    }

    if (type == NT_DATE) {
        const DateTimeNode* d = n.get<const DateTimeNode>();
        if (d->isRelative()) {
            int d_size = conn->has_interval_day() ? 16 : 12;
            if (check_size(d_size, xsink)) {
                return -1;
            }
            qore_pg_interval *i = (qore_pg_interval *)ptr;

            if (conn->has_interval_day()) {
                i->rest.with_day.month = htonl(d->getMonth());
                i->rest.with_day.day = htonl(d->getDay());
            }
            else
                i->rest.month = htonl(d->getMonth());

            if (conn->has_integer_datetimes()) {
                i->time.i = i8MSB(((d->getYear() * 365 * 24 * 3600) + d->getHour() * 3600 + d->getMinute() * 60
                    + d->getSecond()) * 1000000 + d->getMicrosecond());
            } else {
                i->time.f = f8MSB((double)((d->getYear() * 365 * 24 * 3600) + d->getHour() * 3600
                    + d->getMinute() * 60 + d->getSecond()) + (double)d->getMicrosecond() / 1000000.0);
            }

            ptr += d_size;
        } else {
            if (check_size(8, xsink)) {
                return -1;
            }

            if (conn->has_integer_datetimes()) {
                int64 *i = (int64 *)ptr;
                // get number of seconds offset from jan 1 2000 then make it microseconds and add ms
                *i = i8MSB((d->getEpochSecondsUTC() - PGSQL_EPOCH_OFFSET) * 1000000 + d->getMicrosecond());
            } else {
                double *f = (double *)ptr;
                *f = f8MSB((double)((double)d->getEpochSecondsUTC() - PGSQL_EPOCH_OFFSET)
                    + (double)(d->getMicrosecond() / 1000000.0));
            }
            ptr += 8;
        }
        return 0;
    }

    if (type == NT_BINARY) {
        const BinaryNode* b = n.get<const BinaryNode>();
        size_t len = b->size();
        if (check_size(len, xsink)) {
            return -1;
        }
        memcpy(ptr, b->getPtr(), len);
        ptr += len;
        return 0;
    }

    if (type == NT_HASH) {
        const QoreHashNode* h = n.get<const QoreHashNode>();
        QoreValue t = h->getKeyValue("^value^");
        if (t.isNullOrNothing()) {
            if (check_size(-1, xsink)) {
                return -1;
            }
        } else {
            QoreStringValueHelper tmp(t, enc, xsink);
            if (*xsink)
                return -1;
            size_t len = tmp->strlen();
            if (check_size(len, xsink)) {
                return -1;
            }
            memcpy(ptr, tmp->c_str(), len);
            ptr += len;
        }
        return 0;
    }
    return 0;
}

int QorePGBindArray::process_list(const QoreListNode* l, int current, const QoreEncoding* enc, ExceptionSink *xsink) {
    ConstListIterator li(l);
    while (li.next()) {
        qore_type_t ntype;
        // see QorePgsqlStatement::add(): an array element may be stored as a weak or opaque
        // reference, and the iterator yields what the list holds
        QoreValue n = li.getValue().resolveIndirect();
        ntype = n.getType();
        // a PostgreSQL array is rectangular: every element of a dimension is a list of the size of the next
        // dimension, or none is
        bool sub = ntype == NT_LIST;
        if (!level_kind[current]) {
            level_kind[current] = sub ? LK_LIST : LK_VALUE;
            if (sub && new_dimension(n.get<const QoreListNode>(), current + 1, xsink)) {
                return -1;
            }
        } else if ((level_kind[current] == LK_LIST) != sub) {
            xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "a multi-dimensional array must have lists of the same "
                "size at each level: dimension %d has %s and %s", current + 1, sub ? "a value" : "a list",
                sub ? "a list" : "a value");
            return -1;
        }
        if (sub) {
            const QoreListNode* sl = n.get<const QoreListNode>();
            if (static_cast<int>(sl->size()) != dim[current + 1]) {
                xsink->raiseException("DBI:PGSQL:ARRAY-ERROR", "a multi-dimensional array must have lists of the "
                    "same size at each level: dimension %d has lists of %d and %d elements", current + 2,
                    dim[current + 1], static_cast<int>(sl->size()));
                return -1;
            }
            if (process_list(sl, current + 1, enc, xsink))
                return -1;
        } else {
            if (check_type(n, xsink))
                return -1;
            if (ntype == NT_HASH && check_oid(n.get<const QoreHashNode>(), xsink))
                return -1;

            if (bind(n, enc, xsink))
                return -1;
        }
    }
    return 0;
}

#define QPDC_LINE 1
#define QPDC_BLOCK 2

int QorePgsqlStatement::parse(QoreString* str, const QoreListNode* args, ExceptionSink* xsink) {
    return parseIntern(str, args, false, nullptr, xsink);
}

int QorePgsqlStatement::parse(QoreString* str, const QoreListNode* args, const QoreListNode* pvalues,
        ExceptionSink* xsink) {
    return parseIntern(str, args, true, pvalues, xsink);
}

int QorePgsqlStatement::parseIntern(QoreString* str, const QoreListNode* args, bool use_pvalues,
        const QoreListNode* pvalues, ExceptionSink* xsink) {
    char quote = 0;
    const char* p = str->c_str();
    QoreString tmp;
    int index = 0;
    int comment = 0;
    text_markers = 0;

    while (*p) {
        if (!quote) {
            if (!comment) {
                if ((*p) == '-' && (*(p+1)) == '-') {
                    comment = QPDC_LINE;
                    p += 2;
                    continue;
                }

                if ((*p) == '/' && (*(p+1)) == '*') {
                    comment = QPDC_BLOCK;
                    p += 2;
                    continue;
                }
            } else {
                if (comment == QPDC_LINE) {
                    if ((*p) == '\n' || ((*p) == '\r'))
                        comment = 0;
                    ++p;
                    continue;
                }

                assert(comment == QPDC_BLOCK);
                if ((*p) == '*' && (*(p+1)) == '/') {
                    comment = 0;
                    p += 2;
                    continue;
                }

                ++p;
                continue;
            }

            if ((*p) == '%' && (p == str->c_str() || !isalnum(*(p-1)))) { // found value marker
                int offset = p - str->c_str();

                p++;
                QoreValue v = args ? args->retrieveEntry(index++) : QoreValue();
                if ((*p) == 'd') {
                    ++text_markers;
                    DBI_concat_numeric(&tmp, v);
                    str->replace(offset, 2, tmp.c_str());
                    p = str->c_str() + offset + tmp.strlen();
                    tmp.clear();
                    continue;
                }
                if ((*p) == 's') {
                    ++text_markers;
                    if (DBI_concat_string(&tmp, v, xsink))
                        return -1;
                    str->replace(offset, 2, tmp.c_str());
                    p = str->c_str() + offset + tmp.strlen();
                    tmp.clear();
                    continue;
                }
                if ((*p) != 'v') {
                    xsink->raiseException("DBI-EXEC-PARSE-EXCEPTION", "invalid value specification (expecting '%%v' or '%%d', got %%%c)", *p);
                    return -1;
                }
                p++;
                if (isalpha(*p)) {
                    xsink->raiseException("DBI-EXEC-PARSE-EXCEPTION", "invalid value specification (expecting '%%v' or '%%d', got %%v%c*)", *p);
                    return -1;
                }

                // replace value marker with "$<num>"
                // find byte offset in case string buffer is reallocated with replace()
                tmp.sprintf("$%d", nParams + 1);
                str->replace(offset, 2, tmp.c_str());
                p = str->c_str() + offset + tmp.strlen();
                tmp.clear();
                if (use_pvalues) {
                    v = pvalues ? pvalues->retrieveEntry(nParams) : QoreValue();
                }
                if (add(v, xsink))
                    return -1;
                continue;
            }

            // allow escaping of '%' and ':' characters: the backslash is removed and the character after it is taken
            // as it is; the offset is in bytes, as is the removal
            if ((*p) == '\\' && (*(p+1) == ':' || *(p+1) == '%')) {
                size_t offset = p - str->c_str();
                str->replace(offset, 1, "");
                p = str->c_str() + offset + 1;
                continue;
            }
        }

        if (((*p) == '\'') || ((*p) == '\"')) {
            if (!quote)
                quote = *p;
            else if (quote == (*p))
                quote = 0;
            p++;
            continue;
        }

        p++;
    }
    return 0;
}

// hackish way to determine if a pre release 8 server is using int8 or float8 types for datetime values
bool QorePgsqlStatement::checkIntegerDateTimes(ExceptionSink *xsink) {
    // Check for interrupt before query execution
    if (qore_check_cancel(xsink)) {
        return false;
    }

    PGresult* tres = conn->execQuery("select '00:00'::time as \"a\"", 0, nullptr, nullptr, nullptr, nullptr, 1, xsink);
    if (*xsink) {
        return false;
    }
    if (!tres) {
        xsink->raiseException("DBI:PGSQL:ERROR", "Error determining binary date/time format: PQexecParams() returned "
            "NULL");
        return false;
    }
    // make sure and delete the result when we exit
    ON_BLOCK_EXIT(PQclear, tres);

    ExecStatusType rc = PQresultStatus(tres);
    if (rc != PGRES_COMMAND_OK && rc != PGRES_TUPLES_OK) {
        std::string err = conn->getRedactedErrorMessage(tres);
        size_t start = (!err.compare(0, 8, "ERROR:  ") || !err.compare(0, 8, "FATAL:  ")) ? 8 : 0;
        QoreString desc(err.c_str() + start);
        desc.chomp();
        xsink->raiseException("DBI:PGSQL:ERROR", "Error determining binary date/time format: %s", desc.c_str());
        return false;
    }

    // ensure that the result format is what we expect
    if (PQnfields(tres) != 1) {
        xsink->raiseException("DBI:PGSQL:ERROR", "Error determining binary date/time format; expecting 1 column in "
            "test query, got %d", PQnfields(tres));
        return false;
    }
    if (PQntuples(tres) != 1) {
        xsink->raiseException("DBI:PGSQL:ERROR", "Error determining binary date/time format; expecting 1 row in test "
            "query, got %d", PQntuples(tres));
        return false;
    }

    void* data = PQgetvalue(tres, 0, 0);
    int64 val = MSBi8(*((uint64_t*)data));

    return val == 0;
}

int QorePGConnection::readMoneyFracDigits(ExceptionSink* xsink) {
    // the int8 to money cast multiplies by 10 to the power of the number of fractional digits of the currency
    PGresult* tres = execQuery("select 1::int8::money", 0, nullptr, nullptr, nullptr, nullptr, 1, xsink);
    if (*xsink) {
        return -1;
    }
    if (!tres) {
        xsink->raiseException("DBI:PGSQL:ERROR", "error determining the fractional digits of money values: "
            "PQexecParams() returned NULL");
        return -1;
    }
    ON_BLOCK_EXIT(PQclear, tres);

    if (PQresultStatus(tres) != PGRES_TUPLES_OK) {
        QoreString desc(getRedactedErrorMessage(tres).c_str());
        desc.chomp();
        xsink->raiseException("DBI:PGSQL:ERROR", "error determining the fractional digits of money values: %s",
            desc.c_str());
        return -1;
    }

    int64 scale = 0;
    if (PQntuples(tres) == 1 && PQnfields(tres) == 1 && PQgetlength(tres, 0, 0) == (int)sizeof(int64)) {
        scale = MSBi8(*((uint64_t*)PQgetvalue(tres, 0, 0)));
    }
    int digits = 0;
    while (scale > 1 && !(scale % 10)) {
        scale /= 10;
        ++digits;
    }
    if (scale != 1) {
        xsink->raiseException("DBI:PGSQL:ERROR", "error determining the fractional digits of money values: "
            "unexpected result of the query");
        return -1;
    }
    money_frac_digits = digits;
    return 0;
}

int QorePgsqlStatement::checkResultMoney(ExceptionSink* xsink) {
    if (!res || PQresultStatus(res) != PGRES_TUPLES_OK) {
        return 0;
    }
    for (int i = 0, e = PQnfields(res); i < e; ++i) {
        Oid oid = PQftype(res, i);
        if (oid == CASHOID || oid == QPGT_MONEYARRAYOID) {
            return conn->readMoneyFracDigits(xsink);
        }
    }
    return 0;
}

bool QorePgsqlStatement::isKnownType(Oid oid) const {
    if (data_map.find(oid) != data_map.end()) {
        return true;
    }
    if (conn->getExtensionDataFunc(oid)) {
        return true;
    }
    if (array_data_map.find(oid) != array_data_map.end()) {
        return true;
    }
    int ext_elem_oid;
    qore_pg_data_func_t ext_arr_func;
    return conn->getExtensionArrayDataFunc(oid, ext_elem_oid, ext_arr_func);
}

bool QorePgsqlStatement::needsServerFollowup() const {
    if (!res) {
        return false;
    }
    for (int i = 0, e = PQnfields(res); i < e; ++i) {
        Oid oid = PQftype(res, i);
        if (oid == CASHOID || oid == QPGT_MONEYARRAYOID || !isKnownType(oid)) {
            return true;
        }
    }
    return false;
}

static int qpg_append_char_checked(std::string& out, char c, size_t max_len, ExceptionSink* xsink) {
    if (out.size() >= max_len) {
        xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
            "formatted text of anonymous record or array exceeds limit (%zu bytes)", max_len);
        return -1;
    }
    out.push_back(c);
    return 0;
}

static int qpg_append_str_checked(std::string& out, const char* data, size_t len, size_t max_len,
        ExceptionSink* xsink) {
    if (len > max_len || out.size() > max_len - len) {
        xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
            "formatted text of anonymous record or array exceeds limit (%zu bytes)", max_len);
        return -1;
    }
    out.append(data, len);
    return 0;
}

//! returns true for the binary form of a tsquery without nodes: a node count of 0
static bool qpg_is_empty_tsquery(Oid oid, const char* data, int len) {
    static const char no_nodes[4] = {0, 0, 0, 0};
    return oid == TSQUERYOID && len == static_cast<int>(sizeof(no_nodes)) && !memcmp(data, no_nodes, sizeof(no_nodes));
}

static int qpg_append_record_field(const std::string& val, std::string& out, size_t max_len, ExceptionSink* xsink) {
    bool needs_quote = val.empty();
    if (!needs_quote) {
        for (unsigned char c : val) {
            if (c == '"' || c == '\\' || c == '(' || c == ')' || c == ','
                    || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f') {
                needs_quote = true;
                break;
            }
        }
    }
    if (!needs_quote) {
        return qpg_append_str_checked(out, val.data(), val.size(), max_len, xsink);
    }
    if (qpg_append_char_checked(out, '"', max_len, xsink)) {
        return -1;
    }
    for (char c : val) {
        if ((c == '"' || c == '\\') && qpg_append_char_checked(out, c, max_len, xsink)) {
            return -1;
        }
        if (qpg_append_char_checked(out, c, max_len, xsink)) {
            return -1;
        }
    }
    return qpg_append_char_checked(out, '"', max_len, xsink);
}

static int qpg_append_array_elem(const std::string& val, std::string& out, size_t max_len, ExceptionSink* xsink) {
    bool needs_quote = val.empty()
        || (val.size() == 4 && (val[0] == 'N' || val[0] == 'n') && (val[1] == 'U' || val[1] == 'u')
            && (val[2] == 'L' || val[2] == 'l') && (val[3] == 'L' || val[3] == 'l'));
    if (!needs_quote) {
        for (unsigned char c : val) {
            if (c == '"' || c == '\\' || c == '{' || c == '}' || c == ','
                    || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f') {
                needs_quote = true;
                break;
            }
        }
    }
    if (!needs_quote) {
        return qpg_append_str_checked(out, val.data(), val.size(), max_len, xsink);
    }
    if (qpg_append_char_checked(out, '"', max_len, xsink)) {
        return -1;
    }
    for (char c : val) {
        if ((c == '"' || c == '\\') && qpg_append_char_checked(out, '\\', max_len, xsink)) {
            return -1;
        }
        if (qpg_append_char_checked(out, c, max_len, xsink)) {
            return -1;
        }
    }
    return qpg_append_char_checked(out, '"', max_len, xsink);
}

int QorePgsqlStatement::formatUnknownRecordArray(const UnknownArrayCell& cell, size_t dim_idx, size_t& elem_idx,
        std::string& out, ExceptionSink* xsink) const {
    if (dim_idx == 0 && !cell.dims.empty() && cell.lbounds.size() == cell.dims.size()) {
        bool need_dims = false;
        for (size_t d = 0; d < cell.lbounds.size(); ++d) {
            if (cell.lbounds[d] != 1) {
                need_dims = true;
                break;
            }
        }
        if (need_dims) {
            for (size_t d = 0; d < cell.dims.size(); ++d) {
                int64 lb = cell.lbounds[d];
                int64 ub = lb + cell.dims[d] - 1;
                std::string prefix = "[" + std::to_string(lb) + ":" + std::to_string(ub) + "]";
                if (qpg_append_str_checked(out, prefix.data(), prefix.size(), MaxUnknownRecordTextSize, xsink)) {
                    return -1;
                }
            }
            if (qpg_append_char_checked(out, '=', MaxUnknownRecordTextSize, xsink)) {
                return -1;
            }
        }
    }
    if (qpg_append_char_checked(out, '{', MaxUnknownRecordTextSize, xsink)) {
        return -1;
    }
    if (!cell.dims.empty()) {
        int n = cell.dims[dim_idx];
        for (int i = 0; i < n; ++i) {
            if (i > 0 && qpg_append_char_checked(out, ',', MaxUnknownRecordTextSize, xsink)) {
                return -1;
            }
            if (dim_idx + 1 < cell.dims.size()) {
                if (formatUnknownRecordArray(cell, dim_idx + 1, elem_idx, out, xsink)) {
                    return -1;
                }
            } else {
                const UnknownValueSlot& slot = cell.elements[elem_idx++];
                if (slot.kind == UnknownSlotKind::Null) {
                    if (qpg_append_str_checked(out, "NULL", 4, MaxUnknownRecordTextSize, xsink)) {
                        return -1;
                    }
                } else if (slot.kind == UnknownSlotKind::Record) {
                    std::string rec_str;
                    if (formatUnknownRecord(unknown_records[slot.index], rec_str, xsink)
                            || qpg_append_array_elem(rec_str, out, MaxUnknownRecordTextSize, xsink)) {
                        return -1;
                    }
                } else {
                    if (qpg_append_array_elem(unknown_texts[slot.index], out, MaxUnknownRecordTextSize, xsink)) {
                        return -1;
                    }
                }
            }
        }
    }
    return qpg_append_char_checked(out, '}', MaxUnknownRecordTextSize, xsink);
}

int QorePgsqlStatement::formatUnknownRecord(const UnknownRecordNode& rec, std::string& out,
        ExceptionSink* xsink) const {
    if (qpg_append_char_checked(out, '(', MaxUnknownRecordTextSize, xsink)) {
        return -1;
    }
    for (size_t i = 0; i < rec.fields.size(); ++i) {
        if (i > 0 && qpg_append_char_checked(out, ',', MaxUnknownRecordTextSize, xsink)) {
            return -1;
        }
        const UnknownValueSlot& f = rec.fields[i];
        if (f.kind == UnknownSlotKind::Null) {
            // NULL field: empty unquoted slot
            continue;
        }
        if (f.kind == UnknownSlotKind::Record) {
            std::string nested;
            if (formatUnknownRecord(unknown_records[f.index], nested, xsink)
                    || qpg_append_record_field(nested, out, MaxUnknownRecordTextSize, xsink)) {
                return -1;
            }
        } else if (f.kind == UnknownSlotKind::RecordArray) {
            std::string arr_str;
            size_t elem_idx = 0;
            if (formatUnknownRecordArray(unknown_record_arrays[f.index], 0, elem_idx, arr_str, xsink)
                    || qpg_append_record_field(arr_str, out, MaxUnknownRecordTextSize, xsink)) {
                return -1;
            }
        } else {
            if (qpg_append_record_field(unknown_texts[f.index], out, MaxUnknownRecordTextSize, xsink)) {
                return -1;
            }
        }
    }
    return qpg_append_char_checked(out, ')', MaxUnknownRecordTextSize, xsink);
}

QoreStringNode* QorePgsqlStatement::formatUnknownSlot(const UnknownValueSlot& slot, ExceptionSink* xsink) const {
    if (slot.kind == UnknownSlotKind::Record) {
        std::string out;
        if (formatUnknownRecord(unknown_records[slot.index], out, xsink)) {
            return nullptr;
        }
        return new QoreStringNode(out.data(), out.size(), enc);
    }
    if (slot.kind == UnknownSlotKind::RecordArray) {
        std::string out;
        size_t elem_idx = 0;
        if (formatUnknownRecordArray(unknown_record_arrays[slot.index], 0, elem_idx, out, xsink)) {
            return nullptr;
        }
        return new QoreStringNode(out.data(), out.size(), enc);
    }
    const std::string& s = unknown_texts[slot.index];
    return new QoreStringNode(s.data(), s.size(), enc);
}

QoreListNode* QorePgsqlStatement::buildUnknownArrayList(const UnknownArrayCell& cell, size_t dim_idx,
        size_t& elem_idx, ExceptionSink* xsink) const {
    ReferenceHolder<QoreListNode> l(new QoreListNode(autoTypeInfo), xsink);
    int n = cell.dims[dim_idx];
    if (dim_idx + 1 < cell.dims.size()) {
        for (int i = 0; i < n; ++i) {
            QoreListNode* sub = buildUnknownArrayList(cell, dim_idx + 1, elem_idx, xsink);
            if (*xsink) {
                return nullptr;
            }
            l->push(sub, nullptr);
        }
    } else {
        for (int i = 0; i < n; ++i) {
            const UnknownValueSlot& slot = cell.elements[elem_idx++];
            if (slot.kind == UnknownSlotKind::Null) {
                l->push(null(), nullptr);
            } else {
                QoreStringNode* str = formatUnknownSlot(slot, xsink);
                if (*xsink) {
                    return nullptr;
                }
                l->push(str, nullptr);
            }
        }
    }
    return l.release();
}

int QorePgsqlStatement::checkResultUnknownTypes(ExceptionSink* xsink) {
    unknown_cols.clear();
    unknown_texts.clear();
    unknown_records.clear();
    unknown_record_arrays.clear();

    if (!res || PQresultStatus(res) != PGRES_TUPLES_OK) {
        return 0;
    }
    int ncols = PQnfields(res);
    int nrows = PQntuples(res);
    if (!ncols || !nrows) {
        return 0;
    }

    // Find columns whose OID is not natively decoded and have at least one non-NULL value
    std::vector<int> ucols;
    std::unordered_set<Oid> unique_oids;
    for (int j = 0; j < ncols; ++j) {
        Oid oid = PQftype(res, j);
        if (isKnownType(oid)) {
            continue;
        }
        bool any_non_null = false;
        for (int r = 0; r < nrows; ++r) {
            if (!PQgetisnull(res, r, j)) {
                any_non_null = true;
                break;
            }
        }
        if (any_non_null) {
            ucols.push_back(j);
            unique_oids.insert(oid);
        }
    }
    if (ucols.empty()) {
        return 0;
    }

    // Query pg_type once for all unknown column OIDs (and their element OIDs if arrays),
    // with all types and operators explicitly qualified in pg_catalog so search_path cannot hijack them
    struct PgTypeMeta {
        bool is_array = false;
        Oid elem_oid = 0;
        bool has_recv = false;
    };
    std::unordered_map<Oid, PgTypeMeta> type_meta;
    {
        std::string oid_list;
        for (Oid oid : unique_oids) {
            if (!oid_list.empty()) {
                oid_list.push_back(',');
            }
            oid_list.append(std::to_string(oid));
        }
        std::string oid_arr = "'{" + oid_list + "}'::pg_catalog.oid[]";
        std::string sql = "select oid::pg_catalog.text, "
            "(typinput operator(pg_catalog.=) 'pg_catalog.array_in'::pg_catalog.regproc "
            "and typreceive operator(pg_catalog.=) 'pg_catalog.array_recv'::pg_catalog.regproc "
            "and typelem operator(pg_catalog.<>) 0::pg_catalog.oid)::pg_catalog.int4::pg_catalog.text, "
            "typelem::pg_catalog.text, "
            "(typreceive operator(pg_catalog.<>) 0::pg_catalog.regproc)::pg_catalog.int4::pg_catalog.text "
            "from pg_catalog.pg_type where oid operator(pg_catalog.=) any (" + oid_arr
            + ") or oid operator(pg_catalog.=) any (array(select typelem from pg_catalog.pg_type "
            "where oid operator(pg_catalog.=) any (" + oid_arr
            + ") and typelem operator(pg_catalog.<>) 0::pg_catalog.oid))";
        std::unique_ptr<PGresult, decltype(&PQclear)> mres(
            conn->execQuery(sql.c_str(), 0, nullptr, nullptr, nullptr, nullptr, 0, xsink), PQclear);
        if (*xsink || !mres || PQresultStatus(mres.get()) != PGRES_TUPLES_OK) {
            if (!*xsink) {
                xsink->raiseException("DBI:PGSQL:ERROR",
                    "error querying pg_type metadata for unknown result column types");
            }
            return -1;
        }
        for (int r = 0, re = PQntuples(mres.get()); r < re; ++r) {
            Oid oid = static_cast<Oid>(strtoul(PQgetvalue(mres.get(), r, 0), nullptr, 10));
            bool is_arr = atoi(PQgetvalue(mres.get(), r, 1)) != 0;
            Oid elem = static_cast<Oid>(strtoul(PQgetvalue(mres.get(), r, 2), nullptr, 10));
            bool has_recv = atoi(PQgetvalue(mres.get(), r, 3)) != 0;
            PgTypeMeta meta;
            meta.is_array = (oid == QPGT_RECORDARRAYOID) || is_arr;
            meta.elem_oid = (oid == QPGT_RECORDARRAYOID) ? RECORDOID : elem;
            meta.has_recv = has_recv;
            type_meta[oid] = meta;
        }
    }

    struct BinItem {
        Oid oid;
        const char* data;
        int len;
        int col;
    };
    std::vector<BinItem> batch_items;

    constexpr int MaxRecordDepth = 64;
    std::function<int(const char*, int, int, int)> decode_record;
    std::function<int(const char*, int, Oid, Oid, int, int, UnknownArrayCell&)> decode_array =
            [&](const char* data, int len, Oid col_oid, Oid default_elem_oid, int col, int depth,
                UnknownArrayCell& cell) -> int {
        if (depth > MaxRecordDepth) {
            xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                "column '%s' (type ID %u): anonymous record/array nesting depth exceeds limit (%d)",
                PQfname(res, col), col_oid, MaxRecordDepth);
            return -1;
        }
        if (len < 12) {
            xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                "column '%s' (type ID %u): malformed binary array payload (length %d)",
                PQfname(res, col), col_oid, len);
            return -1;
        }
        uint32_t raw_ndim, raw_elem_oid;
        memcpy(&raw_ndim, data, 4);
        memcpy(&raw_elem_oid, data + 8, 4);
        int32_t ndim = static_cast<int32_t>(ntohl(raw_ndim));
        Oid wire_elem_oid = static_cast<Oid>(ntohl(raw_elem_oid));
        if (!wire_elem_oid) {
            wire_elem_oid = default_elem_oid;
        }
        if (ndim == 0) {
            return 0;
        }
        if (ndim < 0 || ndim > 64 || len < 12 + 8 * ndim) {
            xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                "column '%s' (type ID %u): malformed binary array dimensions (%d)",
                PQfname(res, col), col_oid, ndim);
            return -1;
        }
        const char* ptr = data + 12;
        const char* end = data + len;
        std::vector<int> dims(static_cast<size_t>(ndim));
        std::vector<int> lbounds(static_cast<size_t>(ndim));
        size_t total_elems = 1;
        for (int d = 0; d < ndim; ++d) {
            uint32_t raw_dim, raw_lb;
            memcpy(&raw_dim, ptr, 4);
            memcpy(&raw_lb, ptr + 4, 4);
            ptr += 8;
            int32_t dim = static_cast<int32_t>(ntohl(raw_dim));
            int32_t lb = static_cast<int32_t>(ntohl(raw_lb));
            if (dim < 0 || (dim > 0 && total_elems > SIZE_MAX / static_cast<size_t>(dim))) {
                xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                    "column '%s' (type ID %u): invalid binary array dimension (%d)",
                    PQfname(res, col), col_oid, dim);
                return -1;
            }
            dims[d] = dim;
            lbounds[d] = lb;
            total_elems *= static_cast<size_t>(dim);
        }
        // Treat an array with any zero-length dimension as empty without allocating nested lists
        if (total_elems == 0) {
            cell.dims.clear();
            cell.lbounds.clear();
            cell.elements.clear();
            return 0;
        }
        // Validate element count against remaining payload bytes before allocating (each element has a 4-byte length)
        if (total_elems > static_cast<size_t>(end - ptr) / 4) {
            xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                "column '%s' (type ID %u): binary array element count (%zu) exceeds payload size",
                PQfname(res, col), col_oid, total_elems);
            return -1;
        }
        cell.dims = std::move(dims);
        cell.lbounds = std::move(lbounds);
        cell.elements.resize(total_elems);
        for (size_t e = 0; e < total_elems; ++e) {
            if (end - ptr < 4) {
                xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                    "column '%s' (type ID %u): truncated binary array element header",
                    PQfname(res, col), col_oid);
                return -1;
            }
            uint32_t raw_elen;
            memcpy(&raw_elen, ptr, 4);
            ptr += 4;
            int32_t elen = static_cast<int32_t>(ntohl(raw_elen));
            if (elen == -1) {
                cell.elements[e] = UnknownValueSlot{-1, UnknownSlotKind::Null};
                continue;
            }
            if (elen < 0 || elen > end - ptr) {
                xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                    "column '%s' (type ID %u): truncated binary array element value",
                    PQfname(res, col), col_oid);
                return -1;
            }
            if (wire_elem_oid == RECORDOID) {
                int rec_idx = decode_record(ptr, elen, col, depth + 1);
                if (rec_idx < 0) {
                    return -1;
                }
                cell.elements[e] = UnknownValueSlot{rec_idx, UnknownSlotKind::Record};
            } else {
                int item_idx = static_cast<int>(batch_items.size());
                batch_items.push_back(BinItem{wire_elem_oid, ptr, elen, col});
                cell.elements[e] = UnknownValueSlot{item_idx, UnknownSlotKind::Text};
            }
            ptr += elen;
        }
        return 0;
    };

    // Helper to decode a binary anonymous RECORDOID (2249) payload recursively
    decode_record = [&](const char* data, int len, int col, int depth) -> int {
        if (depth > MaxRecordDepth) {
            xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                "column '%s': anonymous record nesting depth exceeds limit (%d)",
                PQfname(res, col), MaxRecordDepth);
            return -1;
        }
        if (len < 4) {
            xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                "column '%s': malformed binary record payload (length %d)",
                PQfname(res, col), len);
            return -1;
        }
        uint32_t raw_nfields;
        memcpy(&raw_nfields, data, 4);
        int32_t nfields = static_cast<int32_t>(ntohl(raw_nfields));
        // Validate field count against remaining payload bytes before allocating (each field has an 8-byte header)
        if (nfields < 0 || static_cast<size_t>(nfields) > static_cast<size_t>(len - 4) / 8) {
            xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                "column '%s': malformed binary record field count (%d) for payload length %d",
                PQfname(res, col), nfields, len);
            return -1;
        }
        const char* ptr = data + 4;
        const char* end = data + len;
        int rec_idx = static_cast<int>(unknown_records.size());
        unknown_records.emplace_back();
        unknown_records[rec_idx].fields.resize(static_cast<size_t>(nfields));
        for (int32_t f = 0; f < nfields; ++f) {
            if (end - ptr < 8) {
                xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                    "column '%s': truncated binary record field header", PQfname(res, col));
                return -1;
            }
            uint32_t raw_oid, raw_flen;
            memcpy(&raw_oid, ptr, 4);
            memcpy(&raw_flen, ptr + 4, 4);
            ptr += 8;
            Oid foid = static_cast<Oid>(ntohl(raw_oid));
            int32_t flen = static_cast<int32_t>(ntohl(raw_flen));
            if (flen == -1) {
                unknown_records[rec_idx].fields[f] = UnknownValueSlot{-1, UnknownSlotKind::Null};
                continue;
            }
            if (flen < 0 || flen > end - ptr) {
                xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                    "column '%s': truncated binary record field value", PQfname(res, col));
                return -1;
            }
            if (foid == RECORDOID) {
                int nested_idx = decode_record(ptr, flen, col, depth + 1);
                if (nested_idx < 0) {
                    return -1;
                }
                unknown_records[rec_idx].fields[f] = UnknownValueSlot{nested_idx, UnknownSlotKind::Record};
            } else if (foid == QPGT_RECORDARRAYOID) {
                // Decode into a local UnknownArrayCell before storing in unknown_record_arrays so
                // recursive emplace_back() calls cannot invalidate the reference
                int arr_idx = static_cast<int>(unknown_record_arrays.size());
                unknown_record_arrays.emplace_back();
                UnknownArrayCell local_cell;
                if (decode_array(ptr, flen, QPGT_RECORDARRAYOID, RECORDOID, col, depth + 1, local_cell)) {
                    return -1;
                }
                unknown_record_arrays[arr_idx] = std::move(local_cell);
                unknown_records[rec_idx].fields[f] = UnknownValueSlot{arr_idx, UnknownSlotKind::RecordArray};
            } else {
                int item_idx = static_cast<int>(batch_items.size());
                batch_items.push_back(BinItem{foid, ptr, flen, col});
                unknown_records[rec_idx].fields[f] = UnknownValueSlot{item_idx, UnknownSlotKind::Text};
            }
            ptr += flen;
        }
        return rec_idx;
    };

    // Collect all binary items to convert across all unknown columns and rows
    for (int col : ucols) {
        Oid col_oid = PQftype(res, col);
        auto mi = type_meta.find(col_oid);
        if (mi == type_meta.end()) {
            xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                "column '%s': don't know how to handle type ID: %u", PQfname(res, col), col_oid);
            return -1;
        }
        const PgTypeMeta& meta = mi->second;
        if (meta.is_array) {
            Oid elem_oid = meta.elem_oid;
            if (elem_oid != RECORDOID) {
                auto emi = type_meta.find(elem_oid);
                if (emi == type_meta.end() || !emi->second.has_recv) {
                    xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                        "column '%s': don't know how to handle type ID: %u", PQfname(res, col), col_oid);
                    return -1;
                }
            }
            UnknownColumnData ucol;
            ucol.is_array = true;
            ucol.array_rows.resize(static_cast<size_t>(nrows));
            for (int r = 0; r < nrows; ++r) {
                if (PQgetisnull(res, r, col)) {
                    continue;
                }
                if (decode_array(PQgetvalue(res, r, col), PQgetlength(res, r, col), col_oid, elem_oid, col, 0,
                        ucol.array_rows[r])) {
                    return -1;
                }
            }
            unknown_cols[col] = std::move(ucol);
        } else if (col_oid == RECORDOID) {
            UnknownColumnData ucol;
            ucol.is_array = false;
            ucol.scalar_rows.resize(static_cast<size_t>(nrows));
            for (int r = 0; r < nrows; ++r) {
                if (PQgetisnull(res, r, col)) {
                    continue;
                }
                int rec_idx = decode_record(PQgetvalue(res, r, col), PQgetlength(res, r, col), col, 0);
                if (rec_idx < 0) {
                    return -1;
                }
                ucol.scalar_rows[r] = UnknownValueSlot{rec_idx, UnknownSlotKind::Record};
            }
            unknown_cols[col] = std::move(ucol);
        } else {
            if (!meta.has_recv) {
                xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                    "column '%s': don't know how to handle type ID: %u", PQfname(res, col), col_oid);
                return -1;
            }
            UnknownColumnData ucol;
            ucol.is_array = false;
            ucol.scalar_rows.resize(static_cast<size_t>(nrows));
            for (int r = 0; r < nrows; ++r) {
                if (PQgetisnull(res, r, col)) {
                    continue;
                }
                int item_idx = static_cast<int>(batch_items.size());
                batch_items.push_back(BinItem{col_oid, PQgetvalue(res, r, col), PQgetlength(res, r, col), col});
                ucol.scalar_rows[r] = UnknownValueSlot{item_idx, UnknownSlotKind::Text};
            }
            unknown_cols[col] = std::move(ucol);
        }
    }

    if (batch_items.empty()) {
        return 0;
    }

    // Protect an open transaction with a savepoint around server-side conversion so a type whose
    // typreceive rejects input (e.g. pg_node_tree) does not abort the caller's transaction
    bool use_savepoint = conn->serverInTransaction();
    if (use_savepoint) {
        std::unique_ptr<PGresult, decltype(&PQclear)> spres(
            conn->execQuery("savepoint qore_pgsql_unknown_conv", 0, nullptr, nullptr, nullptr, nullptr, 0, xsink),
            PQclear);
        if (*xsink || !spres || PQresultStatus(spres.get()) != PGRES_COMMAND_OK) {
            if (!*xsink) {
                xsink->raiseException("DBI:PGSQL:ERROR",
                    "error creating savepoint for unknown column conversion");
            }
            return -1;
        }
    }

    auto cleanup_savepoint = [&](bool rollback) {
        if (!use_savepoint) {
            return;
        }
        ExceptionSink sp_xsink;
        if (rollback) {
            std::unique_ptr<PGresult, decltype(&PQclear)> rres(
                conn->execQuery("rollback to savepoint qore_pgsql_unknown_conv",
                    0, nullptr, nullptr, nullptr, nullptr, 0, &sp_xsink), PQclear);
            sp_xsink.clear();
        }
        std::unique_ptr<PGresult, decltype(&PQclear)> lres(
            conn->execQuery("release savepoint qore_pgsql_unknown_conv",
                0, nullptr, nullptr, nullptr, nullptr, 0, &sp_xsink), PQclear);
        sp_xsink.clear();
    };

    // Convert collected binary items to PostgreSQL text in batches capped at 512 values or 8 MiB
    unknown_texts.resize(batch_items.size());
    constexpr size_t BatchSize = 512;
    constexpr size_t BatchMaxBytes = 8 * 1024 * 1024;
    std::vector<Oid> ptypes;
    std::vector<const char*> pvals;
    std::vector<int> plens;
    std::vector<int> pfmts;
    size_t start = 0;
    while (start < batch_items.size()) {
        size_t count = 0;
        size_t batch_bytes = 0;
        while (start + count < batch_items.size() && count < BatchSize) {
            size_t item_len = static_cast<size_t>(batch_items[start + count].len);
            if (count > 0 && batch_bytes + item_len > BatchMaxBytes) {
                break;
            }
            batch_bytes += item_len;
            ++count;
        }
        ptypes.resize(count);
        pvals.resize(count);
        plens.resize(count);
        pfmts.assign(count, 1);
        std::string sql = "select ";
        for (size_t k = 0; k < count; ++k) {
            if (k > 0) {
                sql.append(",");
            }
            sql.push_back('$');
            sql.append(std::to_string(k + 1));
            const BinItem& item = batch_items[start + k];
            if (qpg_is_empty_tsquery(item.oid, item.data, item.len)) {
                // the server does not read this value back in binary format (PostgreSQL 18.6); its text is empty
                ptypes[k] = TEXTOID;
                pvals[k] = "";
                plens[k] = 0;
                continue;
            }
            ptypes[k] = item.oid;
            pvals[k] = item.data;
            plens[k] = item.len;
        }
        std::unique_ptr<PGresult, decltype(&PQclear)> tres(
            conn->execQuery(sql.c_str(), static_cast<int>(count), ptypes.data(), pvals.data(),
                plens.data(), pfmts.data(), 0, xsink), PQclear);
        if (*xsink || !tres || PQresultStatus(tres.get()) != PGRES_TUPLES_OK
                || PQntuples(tres.get()) != 1 || PQnfields(tres.get()) != static_cast<int>(count)) {
            cleanup_savepoint(true);
            if (!*xsink) {
                // Name the affected column(s) and type OID(s)
                std::unordered_set<int> seen_cols;
                std::string col_desc;
                for (size_t k = 0; k < count; ++k) {
                    int c = batch_items[start + k].col;
                    if (seen_cols.insert(c).second) {
                        if (!col_desc.empty()) {
                            col_desc.append(", ");
                        }
                        col_desc.push_back('\'');
                        col_desc.append(PQfname(res, c));
                        col_desc.append("' (type ID ");
                        col_desc.append(std::to_string(PQftype(res, c)));
                        col_desc.push_back(')');
                    }
                }
                const char* err_msg = tres ? PQresultErrorMessage(tres.get()) : nullptr;
                if (err_msg && *err_msg) {
                    QoreString msg(err_msg);
                    msg.chomp();
                    xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                        "cannot convert column %s to text: %s", col_desc.c_str(), msg.c_str());
                } else {
                    xsink->raiseException("DBI:PGSQL:TYPE-ERROR",
                        "cannot convert column %s to text", col_desc.c_str());
                }
            }
            return -1;
        }
        for (size_t k = 0; k < count; ++k) {
            unknown_texts[start + k].assign(PQgetvalue(tres.get(), 0, static_cast<int>(k)),
                static_cast<size_t>(PQgetlength(tres.get(), 0, static_cast<int>(k))));
        }
        start += count;
    }

    cleanup_savepoint(false);
    return 0;
}

int QorePgsqlStatement::addMoney(QoreValue v, parambuf* pb, ExceptionSink* xsink) {
    // bound as an int8 in the smallest unit of the session's currency, the binary format of money, so that the value
    // does not depend on how the session's lc_monetary setting formats numbers
    // nothing is bound until the value is converted, so that reset() frees nothing for this parameter after an error
    paramTypes[nParams] = 0;
    paramValues[nParams] = 0;
    QoreString str;
    switch (v.getType()) {
        case NT_INT:
            str.sprintf("%lld", (long long)v.getAsBigInt());
            break;
        case NT_FLOAT: {
            double f = v.getAsFloat();
            if (!std::isfinite(f)) {
                xsink->raiseException("DBI:PGSQL:BIND-ERROR", "cannot bind %g as a money value", f);
                ++nParams;
                return -1;
            }
            SimpleRefHolder<QoreNumberNode> n(new QoreNumberNode(f));
            n->getStringRepresentation(str);
            break;
        }
        default: {
            assert(v.getType() == NT_NUMBER);
            const QoreNumberNode* n = v.get<const QoreNumberNode>();
            n->getStringRepresentation(str);
            if (!n->ordinary()) {
                xsink->raiseException("DBI:PGSQL:BIND-ERROR", "cannot bind %s as a money value", str.c_str());
                ++nParams;
                return -1;
            }
            break;
        }
    }

    if (!money_frac_digits_read) {
        if (conn->readMoneyFracDigits(xsink)) {
            ++nParams;
            return -1;
        }
        money_frac_digits_read = true;
    }

    int64 m;
    if (qpg_decimal_to_money(str.c_str(), conn->getMoneyFracDigits(), m)) {
        xsink->raiseException("DBI:PGSQL:BIND-ERROR", "value %s is out of the range of money values with %d "
            "fractional digits", str.c_str(), conn->getMoneyFracDigits());
        ++nParams;
        return -1;
    }
    paramTypes[nParams] = CASHOID;
    pb->assign(m);
    paramValues[nParams] = (char*)&pb->i8;
    paramLengths[nParams] = sizeof(int64);
    paramFormats[nParams] = 1;
    ++nParams;
    return 0;
}

#ifdef _QORE_HAS_CANCELLABLE_POLL
static bool pgsql_copy_result(ExecStatusType status) {
    return status == PGRES_COPY_IN || status == PGRES_COPY_OUT
#ifdef HAVE_PQLIBVERSION
        || status == PGRES_COPY_BOTH  // bidirectional COPY and PQlibVersion arrived in libpq 9.1
#endif
        ;
}

// One monotonic deadline covers sending the command and reading all its results.
static int pgsql_wait_socket(int fd, short events, int64 deadline, ExceptionSink* xsink) {
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    int64 remaining = deadline < 0 ? -1 : deadline - q_clock_getmicros_monotonic() / 1000;
    if (deadline >= 0 && remaining <= 0) {
        return 0;
    }
    struct pollfd pfd{fd, events, 0};
    int rc = qore_cancellable_poll(&pfd, 1, static_cast<int>(remaining), xsink, "executing a PostgreSQL query");
    return rc > 0 ? pfd.revents : rc;
}

static bool pgsql_cancel_query(PGconn* pc, int64 deadline, ExceptionSink* xsink) {
#ifdef LIBPQ_HAS_ASYNC_CANCEL
    std::unique_ptr<PGcancelConn, decltype(&PQcancelFinish)> cancel(PQcancelCreate(pc), PQcancelFinish);
    if (!cancel || !PQcancelStart(cancel.get())) {
        return false;
    }
    PostgresPollingStatusType state = PGRES_POLLING_WRITING;
    while (state == PGRES_POLLING_WRITING || state == PGRES_POLLING_READING) {
        if (pgsql_wait_socket(PQcancelSocket(cancel.get()), state == PGRES_POLLING_WRITING ? POLLOUT : POLLIN,
                deadline, xsink) <= 0) {
            return false;
        }
        state = PQcancelPoll(cancel.get());
    }
    return state == PGRES_POLLING_OK;
#else
    std::unique_ptr<PGcancel, decltype(&PQfreeCancel)> cancel(PQgetCancel(pc), PQfreeCancel);
    char error[256];
    return cancel && PQcancel(cancel.get(), error, sizeof(error));
#endif
}

// Never leave an unread result (or a delayed cancel) for the next borrower. The original Qore
// exception remains on its sink. If the server does not finish, retire the socket so a later
// command cannot consume its result or unknowingly run in another transaction.
static bool pgsql_interrupt_query(PGconn* pc, bool flushed) {
    QoreCancelDeferralHelper defer;
    ExceptionSink cleanup;
    int64 deadline = q_clock_getmicros_monotonic() / 1000 + 1000;
    if (pgsql_cancel_query(pc, deadline, &cleanup) && flushed) {
        while (q_clock_getmicros_monotonic() / 1000 < deadline) {
            if (PQisBusy(pc)) {
                if (pgsql_wait_socket(PQsocket(pc), POLLIN, deadline, &cleanup) <= 0 || !PQconsumeInput(pc)) {
                    break;
                }
                continue;
            }
            std::unique_ptr<PGresult, decltype(&PQclear)> result(PQgetResult(pc), PQclear);
            if (!result) {
                return PQstatus(pc) == CONNECTION_OK;
            }
            auto status = PQresultStatus(result.get());
            if (pgsql_copy_result(status)) {
                break;
            }
        }
    }
    return false;
}
#endif

static bool qpg_is_chunk_status(ExecStatusType status) {
    return false
#ifdef HAVE_PQSETSINGLEROWMODE
        || status == PGRES_SINGLE_TUPLE
#endif
#ifdef HAVE_PQSETCHUNKEDROWSMODE
        || status == PGRES_TUPLES_CHUNK
#endif
        ;
}

//! Counts server payload bytes plus 8 bytes per cell (minimum 8 bytes per row) in a PGresult (qore#10298)
static uint64_t qpg_result_bytes(const PGresult* r) {
    if (!r) {
        return 0;
    }
    int nrows = PQntuples(r);
    if (nrows <= 0) {
        return 0;
    }
    int ncols = PQnfields(r);
    if (ncols <= 0) {
        return static_cast<uint64_t>(nrows) * 8;
    }
    uint64_t total = 0;
    for (int row = 0; row < nrows; ++row) {
        for (int col = 0; col < ncols; ++col) {
            uint64_t cell = PQgetisnull(r, row, col) ? 0 : static_cast<uint64_t>(PQgetlength(r, row, col));
            total += cell + 8;
        }
    }
    return total;
}

//! Appends all rows of src into collected (creating collected with PG_COPYRES_ATTRS on the first row).
//! Zero-column rows (e.g. SELECT FROM t) have no PQsetvalue() calls, so collected holds 0 rows while
//! affectedRows() is preserved via out_cmd_tuples and hasResultData() is false.
static bool qpg_append_result_rows(std::unique_ptr<PGresult, decltype(&PQclear)>& collected, const PGresult* src) {
    int nr = PQntuples(src);
    if (nr <= 0) {
        return true;
    }
    if (!collected) {
        collected.reset(PQcopyResult(src, PG_COPYRES_ATTRS));
        if (!collected) {
            return false;
        }
    }
    int ncols = PQnfields(src);
    int dst_row = PQntuples(collected.get());
    for (int r = 0; r < nr; ++r) {
        for (int c = 0; c < ncols; ++c) {
            int len = PQgetisnull(src, r, c) ? -1 : PQgetlength(src, r, c);
            char* val = len < 0 ? nullptr : PQgetvalue(src, r, c);
            if (!PQsetvalue(collected.get(), dst_row, c, val, len)) {
                return false;
            }
        }
        ++dst_row;
    }
    return true;
}

//! Creates a new modifiable PGRES_TUPLES_OK PGresult containing rows [start_row, PQntuples(src)) of src
static PGresult* qpg_copy_result_slice(const PGresult* src, int start_row) {
    std::unique_ptr<PGresult, decltype(&PQclear)> copy(PQcopyResult(src, PG_COPYRES_ATTRS), PQclear);
    if (!copy) {
        return nullptr;
    }
    int nr = PQntuples(src);
    int ncols = PQnfields(src);
    int dst_row = 0;
    for (int r = start_row; r < nr; ++r) {
        for (int c = 0; c < ncols; ++c) {
            int len = PQgetisnull(src, r, c) ? -1 : PQgetlength(src, r, c);
            char* val = len < 0 ? nullptr : PQgetvalue(src, r, c);
            if (!PQsetvalue(copy.get(), dst_row, c, val, len)) {
                return nullptr;
            }
        }
        ++dst_row;
    }
    return copy.release();
}

PGresult* QorePGConnection::execQuery(const char* sql, int nparams, const Oid* types, const char* const* values,
        const int* lengths, const int* formats, int result_format, ExceptionSink* xsink, Request request,
        bool enforce_size_limit, int* out_cmd_tuples, QorePgsqlPreparedStatement* stream_stmt) {
    // libpq reports an unknown transaction state once the connection is lost, so the state is read before the send
    const bool tx_before = wasInTransaction(serverInTransaction());
    PGresult* res = execQueryImpl(sql, nparams, types, values, lengths, formats, result_format, xsink, request,
        enforce_size_limit, out_cmd_tuples, stream_stmt);
    if (!active_stream) {
        rememberStatus();
    }
    if (tx_before && pc && PQstatus(pc) == CONNECTION_BAD) {
        // the transaction was lost with its session; nothing may run on the session that replaces it until the
        // caller ends the transaction (a statement that resets the connection decides its own outcome, see
        // QorePgsqlStatement::execIntern())
        tx_lost = true;
    }
    return res;
}

//! limits the waits at the start and end of a transaction while requests to stop the thread are held back
/** Qore holds them back for a rollback (qore#9799), so nothing else would end the wait for a server that does not
    answer.  The option "query-timeout" applies instead if it is set.  When the time is over and the server does not
    confirm a cancellation either, the connection is closed, which ends the transaction as well.
*/
class QpgWaitLimit {
public:
    //! the limit in milliseconds
    static constexpr int Ms = 30000;

    DLLLOCAL QpgWaitLimit(bool& flag) : flag(flag), saved(flag) {
#ifdef _QORE_HAS_CANCELLABLE_POLL
        flag = qore_is_cancel_deferred();
#endif
    }

    DLLLOCAL ~QpgWaitLimit() {
        flag = saved;
    }

    QpgWaitLimit(const QpgWaitLimit&) = delete;
    QpgWaitLimit& operator=(const QpgWaitLimit&) = delete;

private:
    bool& flag;
    const bool saved;
};

PGresult* QorePGConnection::getNextStreamResult(ExceptionSink* xsink) {
    if (!pc) {
        if (!*xsink) {
            xsink->raiseException("DBI:PGSQL:CONNECTION-ERROR", "the PostgreSQL session closed; "
                "close and reopen the datasource before issuing another command");
        }
        return nullptr;
    }
    if (*xsink || qore_check_cancel(xsink, "reading PostgreSQL query results")) {
#ifdef _QORE_HAS_CANCELLABLE_POLL
        if (PQtransactionStatus(pc) == PQTRANS_ACTIVE && !pgsql_interrupt_query(pc, true)) {
            PQfinish(pc);
            pc = nullptr;
        }
#endif
        return nullptr;
    }
#ifndef _QORE_HAS_CANCELLABLE_POLL
    return PQgetResult(pc);
#else
    const int timeout_ms = opt_query_timeout > 0 ? opt_query_timeout : (limit_wait ? QpgWaitLimit::Ms : 0);
    int64 deadline = timeout_ms ? q_clock_getmicros_monotonic() / 1000 + timeout_ms : -1;
    bool blocking = !PQisnonblocking(pc);
    if (blocking && PQsetnonblocking(pc, 1)) {
        if (PQtransactionStatus(pc) == PQTRANS_ACTIVE && !pgsql_interrupt_query(pc, true)) {
            PQfinish(pc);
            pc = nullptr;
        }
        xsink->raiseException("DBI:PGSQL:CONNECTION-ERROR", "failed to set non-blocking mode on PostgreSQL socket");
        return nullptr;
    }
    struct RestoreBlocking {
        PGconn*& pc;
        bool restore;
        ~RestoreBlocking() {
            if (restore && pc) {
                PQsetnonblocking(pc, 0);
            }
        }
    } restore{pc, blocking};

    for (;;) {
        if (!PQisBusy(pc)) {
            return PQgetResult(pc);
        }
        int events = pgsql_wait_socket(PQsocket(pc), POLLIN, deadline, xsink);
        if (events <= 0) {
            if (!*xsink) {
                if (!events) {
                    xsink->raiseException("DBI:PGSQL:QUERY-TIMEOUT", "PostgreSQL query exceeded %d milliseconds",
                        timeout_ms);
                } else {
                    xsink->raiseErrnoException("DBI:PGSQL:ERROR", errno, "waiting for PostgreSQL");
                }
            }
            if (!pgsql_interrupt_query(pc, true)) {
                PQfinish(pc);
                pc = nullptr;
            }
            return nullptr;
        }
        if ((events & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) && !PQconsumeInput(pc)) {
            PGresult* r = PQgetResult(pc);
            if (r) {
                return r;
            }
            if (wasInTransaction(serverInTransaction())) {
                tx_lost = true;
            }
            doLostConnectionError(wasInTransaction(serverInTransaction()), nullptr, xsink);
            return nullptr;
        }
    }
#endif
}

PGresult* QorePGConnection::drainStreamRemaining(ExceptionSink* xsink) {
    PGresult* trailing_err = nullptr;
    while (pc) {
        PGresult* rem = getNextStreamResult(xsink);
        if (*xsink) {
            if (rem) {
                PQclear(rem);
            }
            if (trailing_err) {
                PQclear(trailing_err);
                trailing_err = nullptr;
            }
            return nullptr;
        }
        if (!rem) {
            break;
        }
        if (!trailing_err && PQresultStatus(rem) == PGRES_FATAL_ERROR) {
            trailing_err = rem;
        } else {
            PQclear(rem);
        }
    }
    return trailing_err;
}

int QorePGConnection::materializeActiveStream(ExceptionSink* xsink) {
    if (!active_stream) {
        return 0;
    }
    QorePgsqlPreparedStatement* s = active_stream;
    return s->materializeStream(xsink);
}

void QorePGConnection::closeActiveStream(QorePgsqlPreparedStatement* stmt, bool in_tx) {
    if (active_stream != stmt) {
        return;
    }
    active_stream = nullptr;
    if (!pc) {
        return;
    }
#ifdef _QORE_HAS_CANCELLABLE_POLL
    if (in_tx) {
        // Inside an open transaction: drain and discard remaining rows WITHOUT cancelling so the transaction
        // stays usable (cancelling a query in PostgreSQL aborts the enclosing transaction)
        const int timeout_ms = opt_query_timeout > 0 ? opt_query_timeout : (limit_wait ? QpgWaitLimit::Ms : 0);
        int64 deadline = timeout_ms ? q_clock_getmicros_monotonic() / 1000 + timeout_ms : -1;
        bool blocking = !PQisnonblocking(pc);
        if (blocking) {
            PQsetnonblocking(pc, 1);
        }
        bool drained = false;
        ExceptionSink drain_xsink;
        for (;;) {
            while (!PQisBusy(pc)) {
                PGresult* r = PQgetResult(pc);
                if (!r) {
                    drained = true;
                    break;
                }
                PQclear(r);
            }
            if (drained) {
                break;
            }
            int events = pgsql_wait_socket(PQsocket(pc), POLLIN, deadline, &drain_xsink);
            if (events <= 0 || !PQconsumeInput(pc)) {
                break;
            }
        }
        drain_xsink.clear();
        if (blocking && pc) {
            PQsetnonblocking(pc, 0);
        }
        if (!drained && pc) {
            if (!pgsql_interrupt_query(pc, true)) {
                PQfinish(pc);
                pc = nullptr;
            }
        }
    } else {
        if (!pgsql_interrupt_query(pc, true)) {
            PQfinish(pc);
            pc = nullptr;
        }
    }
#else
    while (PGresult* r = PQgetResult(pc)) {
        PQclear(r);
    }
#endif
    rememberStatus();
}

void QorePGConnection::abortActiveStream(QorePgsqlPreparedStatement* stmt) {
    if (stmt) {
        stmt->detachStream();
    }
    if (active_stream == stmt) {
        active_stream = nullptr;
    }
    if (!pc) {
        return;
    }
#ifdef _QORE_HAS_CANCELLABLE_POLL
    if (PQtransactionStatus(pc) == PQTRANS_ACTIVE && !pgsql_interrupt_query(pc, true)) {
        PQfinish(pc);
        pc = nullptr;
    }
#else
    while (PGresult* r = PQgetResult(pc)) {
        PQclear(r);
    }
#endif
    rememberStatus();
}

PGresult* QorePGConnection::execQueryImpl(const char* sql, int nparams, const Oid* types, const char* const* values,
        const int* lengths, const int* formats, int result_format, ExceptionSink* xsink, Request request,
        bool enforce_size_limit, int* out_cmd_tuples, QorePgsqlPreparedStatement* stream_stmt) {
    command_sent = false;
    if (out_cmd_tuples) {
        *out_cmd_tuples = -1;
    }
    if (active_stream) {
        if (materializeActiveStream(xsink)) {
            return nullptr;
        }
    }
    if (!pc) {
        xsink->raiseException("DBI:PGSQL:CONNECTION-ERROR", "the PostgreSQL session closed during cancellation; "
            "close and reopen the datasource before issuing another command");
        return nullptr;
    }
    if (qore_check_cancel(xsink, "executing a PostgreSQL query")) {
        return nullptr;
    }
    const bool enforce_limit = (enforce_size_limit && opt_max_response_size > 0 && request == Request::Execute);
#if defined(_QORE_HAS_CANCELLABLE_POLL) && (defined(HAVE_PQSETCHUNKEDROWSMODE) || defined(HAVE_PQSETSINGLEROWMODE))
    const bool want_stream = (stream_stmt != nullptr && opt_stream_rows > 0 && request == Request::Execute);
#else
    const bool want_stream = false;
    (void)stream_stmt;
#endif
#ifndef _QORE_HAS_CANCELLABLE_POLL
    QorePGCancelHelper cancel(pc);
    command_sent = PQstatus(pc) == CONNECTION_OK && PQtransactionStatus(pc) != PQTRANS_ACTIVE;
    if (request == Request::Prepare) {
        return PQprepare(pc, "", sql, nparams, types);
    }
    if (request == Request::Describe) {
        return PQdescribePrepared(pc, "");
    }
    PGresult* r = nparams < 0 ? PQexec(pc, sql)
        : PQexecParams(pc, sql, nparams, types, values, lengths, formats, result_format);
    if (enforce_limit && r && PQresultStatus(r) == PGRES_TUPLES_OK
            && qpg_result_bytes(r) > static_cast<uint64_t>(opt_max_response_size)) {
        PQclear(r);
        xsink->raiseException("DBI:PGSQL:RESPONSE-SIZE-ERROR",
            "PostgreSQL query result size exceeded max_response_size limit of %lld bytes",
            static_cast<long long>(opt_max_response_size));
        return nullptr;
    }
    return r;
#else
    const int timeout_ms = opt_query_timeout > 0 ? opt_query_timeout : (limit_wait ? QpgWaitLimit::Ms : 0);
    int64 deadline = timeout_ms ? q_clock_getmicros_monotonic() / 1000 + timeout_ms : -1;
    bool blocking = !PQisnonblocking(pc);
    if (blocking && PQsetnonblocking(pc, 1)) {
        return nullptr;
    }
    // libpq can write to the socket before it reports an error, so only a connection that is already known to be lost,
    // or that is still busy with a command (libpq refuses another one), proves that nothing was sent
    command_sent = PQstatus(pc) == CONNECTION_OK && PQtransactionStatus(pc) != PQTRANS_ACTIVE;
    struct RestoreBlocking {
        PGconn*& pc;
        bool restore;
        ~RestoreBlocking() {
            if (restore && pc) {
                PQsetnonblocking(pc, 0);
            }
        }
    } restore{pc, blocking};
    int sent;
    if (request == Request::Prepare) {
        sent = PQsendPrepare(pc, "", sql, nparams, types);
    } else if (request == Request::Describe) {
        sent = PQsendDescribePrepared(pc, "");
    } else {
        sent = nparams < 0 ? PQsendQuery(pc, sql)
            : PQsendQueryParams(pc, sql, nparams, types, values, lengths, formats, result_format);
    }
    if (!sent) {
        return nullptr;
    }

    if (want_stream) {
#ifdef HAVE_PQSETCHUNKEDROWSMODE
        int chunk_rows = enforce_limit ? 1 : opt_stream_rows;
        PQsetChunkedRowsMode(pc, chunk_rows);
#elif defined(HAVE_PQSETSINGLEROWMODE)
        PQsetSingleRowMode(pc);
#endif
    } else if (enforce_limit) {
#ifdef HAVE_PQSETCHUNKEDROWSMODE
        PQsetChunkedRowsMode(pc, 1);
#elif defined(HAVE_PQSETSINGLEROWMODE)
        PQsetSingleRowMode(pc);
#endif
    }

    const bool tx_before_send = wasInTransaction(serverInTransaction());
    std::unique_ptr<PGresult, decltype(&PQclear)> last(nullptr, PQclear);
    std::unique_ptr<PGresult, decltype(&PQclear)> collected(nullptr, PQclear);
    uint64_t received_bytes = 0;
    bool statement_finished = false;
    bool flushed = false;
    for (;;) {
        if (!flushed) {
            int rc = PQflush(pc);
            if (rc < 0) {
                return nullptr;
            }
            flushed = !rc;
        }
        if (flushed && !PQisBusy(pc)) {
            PGresult* result = PQgetResult(pc);
            if (!result) {
                return last.release();
            }
            auto status = PQresultStatus(result);
            if ((want_stream || enforce_limit) && qpg_is_chunk_status(status)) {
                received_bytes += qpg_result_bytes(result);
                if (enforce_limit && received_bytes > static_cast<uint64_t>(opt_max_response_size)) {
                    PQclear(result);
                    collected.reset();
                    last.reset();
                    if (!pgsql_interrupt_query(pc, flushed)) {
                        PQfinish(pc);
                        pc = nullptr;
                    }
                    xsink->raiseException("DBI:PGSQL:RESPONSE-SIZE-ERROR",
                        "PostgreSQL query result size exceeded max_response_size limit of %lld bytes",
                        static_cast<long long>(opt_max_response_size));
                    return nullptr;
                }
                if (statement_finished) {
                    collected.reset();
                    statement_finished = false;
                }
                if (want_stream) {
                    int nr = PQntuples(result);
                    if (nr > 0) {
                        if (out_cmd_tuples) {
                            const char* ct = PQcmdTuples(result);
                            if (ct && *ct) {
                                *out_cmd_tuples = atoi(ct);
                            }
                        }
                        stream_stmt->beginStream(received_bytes, nr, tx_before_send);
                        return result;
                    }
                    PQclear(result);
                    continue;
                }
                if (out_cmd_tuples) {
                    const char* ct = PQcmdTuples(result);
                    if (ct && *ct) {
                        *out_cmd_tuples = atoi(ct);
                    }
                }
                if (!qpg_append_result_rows(collected, result)) {
                    PQclear(result);
                    collected.reset();
                    last.reset();
                    if (!pgsql_interrupt_query(pc, flushed)) {
                        PQfinish(pc);
                        pc = nullptr;
                    }
                    xsink->raiseException("DBI:PGSQL:MEMORY-ERROR",
                        "out of memory collecting PostgreSQL query result");
                    return nullptr;
                }
                PQclear(result);
                continue;
            }
            if (enforce_limit && status == PGRES_TUPLES_OK) {
                received_bytes += qpg_result_bytes(result);
                if (received_bytes > static_cast<uint64_t>(opt_max_response_size)) {
                    PQclear(result);
                    collected.reset();
                    last.reset();
                    if (!pgsql_interrupt_query(pc, flushed)) {
                        PQfinish(pc);
                        pc = nullptr;
                    }
                    xsink->raiseException("DBI:PGSQL:RESPONSE-SIZE-ERROR",
                        "PostgreSQL query result size exceeded max_response_size limit of %lld bytes",
                        static_cast<long long>(opt_max_response_size));
                    return nullptr;
                }
                if (statement_finished) {
                    collected.reset();
                }
                statement_finished = true;
                if (collected) {
                    if (out_cmd_tuples) {
                        const char* ct = PQcmdTuples(result);
                        if (ct && *ct) {
                            *out_cmd_tuples = atoi(ct);
                        } else if (*out_cmd_tuples < 0) {
                            *out_cmd_tuples = 0;
                        }
                    }
                    PQclear(result);
                    last = std::move(collected);
                    continue;
                }
                if (out_cmd_tuples) {
                    *out_cmd_tuples = -1;
                }
            } else if (status == PGRES_FATAL_ERROR || status == PGRES_COMMAND_OK || status == PGRES_EMPTY_QUERY) {
                collected.reset();
                if (out_cmd_tuples) {
                    *out_cmd_tuples = -1;
                }
                statement_finished = true;
            }
            last.reset(result);
            if (pgsql_copy_result(status)) {
                if (out_cmd_tuples) {
                    *out_cmd_tuples = -1;
                }
                return last.release();
            }
            continue;
        }

        int events = pgsql_wait_socket(PQsocket(pc), flushed ? POLLIN : POLLIN | POLLOUT, deadline, xsink);
        if (events <= 0) {
            if (!*xsink) {
                if (!events) {
                    xsink->raiseException("DBI:PGSQL:QUERY-TIMEOUT", "PostgreSQL query exceeded %d milliseconds",
                        timeout_ms);
                } else {
                    xsink->raiseErrnoException("DBI:PGSQL:ERROR", errno, "waiting for PostgreSQL");
                }
            }
            if (!pgsql_interrupt_query(pc, flushed)) {
                PQfinish(pc);
                pc = nullptr;
            }
            return nullptr;
        }
        if ((events & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) && !PQconsumeInput(pc)) {
            // libpq can still have an error result for the command after detecting connection loss.
            return PQgetResult(pc);
        }
    }
#endif
}

// skip leading ASCII whitespace and SQL comments (-- ... \n and /* ... */), then classify transaction-control SQL
// statements that must never be silently re-executed on a new session after PQreset() (qore#9575)
static const char* qpg_skip_ws_and_comments(const char* p) {
    while (p && *p) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == '\f' || *p == '\v') {
            ++p;
            continue;
        }
        if (p[0] == '-' && p[1] == '-') {
            p += 2;
            // the server ends the comment at a carriage return as well
            while (*p && *p != '\n' && *p != '\r') {
                ++p;
            }
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            int depth = 1;
            while (*p && depth > 0) {
                if (p[0] == '/' && p[1] == '*') {
                    ++depth;
                    p += 2;
                } else if (p[0] == '*' && p[1] == '/') {
                    --depth;
                    p += 2;
                } else {
                    ++p;
                }
            }
            continue;
        }
        break;
    }
    return p;
}

static bool qpg_kw_match(const char* p, const char* kw, const char** after = nullptr) {
    size_t len = strlen(kw);
    if (strncasecmp(p, kw, len) != 0) {
        return false;
    }
    unsigned char next = static_cast<unsigned char>(p[len]);
    if (isalnum(next) || next == '_') {
        return false;
    }
    if (after) {
        *after = p + len;
    }
    return true;
}

// skip what can be before the first statement; the server ignores empty statements
static const char* qpg_first_statement(const char* sql) {
    const char* p = qpg_skip_ws_and_comments(sql);
    while (p && *p == ';') {
        p = qpg_skip_ws_and_comments(p + 1);
    }
    return p;
}

// returns true if a statement that the server commits on its own changes nothing: BEGIN, and outside autocommit mode a
// plain query, which a datasource sends without BEGIN.  Such a statement can be executed again when its answer is lost
// (a query that changes data through a function is not recognized; it needs a transaction).  Nothing can follow the
// statement, as the server refuses more than one with the extended protocol, with which the driver sends them
static bool qpg_commits_nothing(const char* sql, bool autocommit) {
    const char* p = qpg_first_statement(sql);
    if (!p || !*p) {
        return true;
    }
    const char* next = nullptr;
    if (qpg_kw_match(p, "begin")) {
        return true;
    }
    if (qpg_kw_match(p, "start", &next)) {
        next = qpg_skip_ws_and_comments(next);
        return next && qpg_kw_match(next, "transaction");
    }
    return !autocommit && (qpg_kw_match(p, "select") || qpg_kw_match(p, "values") || qpg_kw_match(p, "table")
        || qpg_kw_match(p, "show"));
}

static QpgTxControl qpg_classify_tx_control_sql(const char* sql) {
    const char* p = qpg_first_statement(sql);
    if (!p || !*p) {
        return QpgTxControl::None;
    }
    const char* next = nullptr;
    if (qpg_kw_match(p, "commit", &next)) {
        next = qpg_skip_ws_and_comments(next);
        return next && qpg_kw_match(next, "prepared") ? QpgTxControl::CommitPrepared : QpgTxControl::Commit;
    }
    if (qpg_kw_match(p, "end")) {
        return QpgTxControl::Commit;
    }
    if (qpg_kw_match(p, "rollback", &next) || qpg_kw_match(p, "abort", &next)) {
        // ROLLBACK [WORK | TRANSACTION] ends the transaction; ROLLBACK TO SAVEPOINT and ROLLBACK PREPARED do not
        next = qpg_skip_ws_and_comments(next);
        const char* after = nullptr;
        if (next && (qpg_kw_match(next, "work", &after) || qpg_kw_match(next, "transaction", &after))) {
            next = qpg_skip_ws_and_comments(after);
        }
        if (next && (qpg_kw_match(next, "to") || qpg_kw_match(next, "prepared"))) {
            return QpgTxControl::Other;
        }
        return QpgTxControl::Rollback;
    }
    if (qpg_kw_match(p, "savepoint") || qpg_kw_match(p, "release")) {
        return QpgTxControl::Other;
    }
    next = nullptr;
    if (qpg_kw_match(p, "prepare", &next)) {
        next = qpg_skip_ws_and_comments(next);
        if (next && qpg_kw_match(next, "transaction")) {
            return QpgTxControl::Prepare;
        }
    }
    return QpgTxControl::None;
}

int QorePgsqlStatement::execIntern(const char* sql, ExceptionSink* xsink, QpgTxControl tx_ctrl,
        QorePgsqlPreparedStatement* stream_stmt) {
    if (tx_ctrl == QpgTxControl::None) {
        tx_ctrl = qpg_classify_tx_control_sql(sql);
    }
    result_committed = false;
    bool outcome_unknown = false;
    int rc = execCommand(sql, xsink, tx_ctrl, outcome_unknown, stream_stmt);
    if (rc && outcome_unknown) {
        recordCommitted();
        QorePGConnection::markCommitOutcomeUnknown(xsink);
    } else if (rc) {
        conn->markIfPartlyCommitted(xsink);
    }
    return rc;
}

int QorePgsqlStatement::execCommand(const char* sql, ExceptionSink* xsink, QpgTxControl tx_ctrl,
        bool& outcome_unknown, QorePgsqlPreparedStatement* stream_stmt) {
    assert(!res);
    //printd(5, "QorePgsqlStatement::execCommand() this: %p sql: %s nParams: %d\n", this, sql, nParams);

    // Check for interrupt before query execution
    if (qore_check_cancel(xsink)) {
        return -1;
    }

    // a transaction that was lost with its session has been reported; the new session is idle, so nothing may run on
    // it until the caller ends the lost transaction: a statement would be committed on its own (qore#9575)
    if (conn->transactionLost()) {
        if (tx_ctrl == QpgTxControl::Rollback) {
            // ends the lost transaction; the statement itself runs on the new session as the caller wrote it
            if (conn->endLostTransaction(xsink)) {
                return -1;
            }
        } else {
            if (tx_ctrl == QpgTxControl::Commit) {
                // the caller's commit() or COMMIT is refused and ends the lost transaction, as a failed commit does
                conn->setTransactionLost(false);
            }
            conn->doLostConnectionError(true, nullptr, xsink);
            return -1;
        }
    }

    // Finish or abort any active stream BEFORE reading server_tx and statementCommits(), because while a stream is
    // open libpq reports PQTRANS_ACTIVE rather than PQTRANS_IDLE / PQTRANS_INTRANS (qore#10298 S1, S3)
    if (conn->getActiveStream()) {
        if (tx_ctrl == QpgTxControl::Rollback) {
            conn->abortActiveStream(conn->getActiveStream());
        } else if (conn->materializeActiveStream(xsink)) {
            return -1;
        }
    }

    // the server's report of an open transaction is read now: it is unknown once the connection is lost
    const bool server_tx = conn->serverInTransaction();
    const bool ends_tx = tx_ctrl == QpgTxControl::Commit || tx_ctrl == QpgTxControl::Prepare;
    // any other statement commits as well when the server has no transaction open
    const bool can_commit = tx_ctrl == QpgTxControl::None && !qpg_commits_nothing(sql, conn->autoCommit());
    // A prepared transaction is independent of this session. A failed local transaction
    // cannot commit, even if its final ROLLBACK response is lost.
    const bool may_finish = (ends_tx && !conn->serverTransactionFailed())
        || (tx_ctrl == QpgTxControl::CommitPrepared && !server_tx);
    bool commits = may_finish || (can_commit && conn->statementCommits());
    // Do not stream a statement that the server commits on its own unless it is a plain query
    // (closing early in autocommit would cancel and roll back INSERT/UPDATE/DELETE ... RETURNING)
    QorePgsqlPreparedStatement* eff_stream = (stream_stmt && tx_ctrl == QpgTxControl::None
        && !(commits && !qpg_commits_nothing(sql, false))) ? stream_stmt : nullptr;

    cmd_tuples = -1;
    res = conn->execQuery(sql, nParams, paramTypes, paramValues, paramLengths, paramFormats, 1, xsink,
        QorePGConnection::Request::Execute, true, &cmd_tuples, eff_stream);
    // true until the server's answer is known; also for a wait that a timeout or a cancellation has ended, and for an
    // error in the session settings that are checked after the command
    outcome_unknown = commits && conn->commandSent();
    if (*xsink) {
        return -1;
    }
    ExecStatusType rc = PQresultStatus(res);
    //printd(5, "QorePgsqlStatement::execIntern() rc: %d\n", rc);
    if (eff_stream && qpg_is_chunk_status(rc)) {
        // Columns needing server-side lookup (money or unknown types) must materialize the result first
        if (needsServerFollowup()) {
            if (eff_stream->materializeStream(xsink)) {
                return -1;
            }
            if (checkResultMoney(xsink)) {
                return -1;
            }
            return checkResultUnknownTypes(xsink);
        }
        return 0;
    }
    if (rc == PGRES_COMMAND_OK || rc == PGRES_TUPLES_OK) {
        if (ends_tx && !strcmp(PQcmdStatus(res), "ROLLBACK")) {
            // the server's answer to the COMMIT or PREPARE TRANSACTION of a failed transaction: it has rolled the
            // transaction back, which is no success, as all its work is gone (qore#9797)
            outcome_unknown = false;
            conn->doRefusedCommitError(tx_ctrl == QpgTxControl::Prepare, res, xsink);
            // the transaction that ended can have set the declared zone
            conn->checkSessionTimeZone(xsink);
            return -1;
        } else if (commits && tx_ctrl != QpgTxControl::Prepare) {
            recordCommitted();
        }
        // The answer is known. A plain query needs no warning for a local error reading its result,
        // even in autocommit mode where a lost answer is treated conservatively.
        result_committed = outcome_unknown = commits && !qpg_commits_nothing(sql, false);
        // a transaction that set the declared zone may have just ended
        if (conn->checkSessionTimeZone(xsink)) {
            return -1;
        }
        if (checkResultMoney(xsink)) {
            return -1;
        }
        return checkResultUnknownTypes(xsink);
    }

    bool lost_connection = false;
    // check if we have disconnected from the server
    if (rc == PGRES_FATAL_ERROR) {
        ConnStatusType cs = PQstatus(conn->get());
        //printd(5, "QorePgsqlStatement::execIntern() this: %p status: %d (OK: %d, BAD: %d)\n", this, cs,
        //    CONNECTION_OK, CONNECTION_BAD);
        // try to reestablish the connection
        if (cs == CONNECTION_BAD) {
            lost_connection = true;
            // first check if a transaction was in progress or if this is a transaction-control statement:
            // transaction-control statements (commit/rollback/savepoint) must never be re-executed on a
            // new session after PQreset() (qore#9575)
            bool in_trans = conn->wasInTransaction(server_tx);
            bool no_retry = in_trans || tx_ctrl != QpgTxControl::None;
            if (no_retry) {
                if (may_finish && conn->commandSent()) {
                    conn->doLostCommitError(tx_ctrl == QpgTxControl::Prepare, res, xsink);
                } else {
                    conn->doLostConnectionError(true, res, xsink);
                }
                // the new session is idle: later statements of the lost transaction must raise until the caller ends
                // it; a commit or rollback that was lost has ended it
                conn->setTransactionLost(in_trans && tx_ctrl != QpgTxControl::Commit
                    && tx_ctrl != QpgTxControl::Rollback);
            }

            printd(5, "QorePgsqlStatement::execIntern() this: %p connection to server lost (transaction status: %d, "
                "tx_ctrl: %d); trying to reconnect; current sql: %s\n", this, in_trans, (int)tx_ctrl, sql);

            // Check for interrupt before reconnection attempt
            if (qore_check_cancel(xsink)) {
                return -1;
            }

            // the sandbox must allow the reconnect; when it is refused, no connection is made, and the connection is
            // aborted when the driver call ends
            if (conn->checkReconnect(xsink)) {
                PQclear(res);
                res = nullptr;
                return -1;
            }

            conn->resetConnection();

            // a new session has the server's default client encoding and zone; set the connection's own before
            // anything else runs
            if (PQstatus(conn->get()) == CONNECTION_OK && conn->restoreSession(xsink)) {
                PQclear(res);
                res = nullptr;
                return -1;
            }

            // only execute again if the connection was not aborted while in a transaction or on transaction control
            if (!no_retry) {
                // Check for interrupt before re-executing query
                if (qore_check_cancel(xsink)) {
                    PQclear(res);
                    res = nullptr;
                    return -1;
                }
                PQclear(res);
                // the state was unknown at the first attempt if the connection was lost already; the new session is idle
                commits = can_commit && conn->statementCommits();
                eff_stream = (stream_stmt && tx_ctrl == QpgTxControl::None
                    && !(commits && !qpg_commits_nothing(sql, false))) ? stream_stmt : nullptr;
                cmd_tuples = -1;
                res = conn->execQuery(sql, nParams, paramTypes, paramValues, paramLengths, paramFormats, 1, xsink,
                    QorePGConnection::Request::Execute, true, &cmd_tuples, eff_stream);
                // an error of this attempt says nothing about the first one, which the server can have committed
                outcome_unknown = outcome_unknown || (commits && conn->commandSent());
                if (*xsink) {
                    return -1;
                }
                if (eff_stream && res && qpg_is_chunk_status(PQresultStatus(res))) {
                    if (needsServerFollowup()) {
                        if (eff_stream->materializeStream(xsink)) {
                            return -1;
                        }
                        if (checkResultMoney(xsink)) {
                            return -1;
                        }
                        return checkResultUnknownTypes(xsink);
                    }
                    return 0;
                }
            }
        } else if (res) {
            // the server has answered that the command failed
            outcome_unknown = false;
        }
    }

    int result = conn->checkClearResult(lost_connection, res, xsink);
    if (!result && commits) {
        // executed again on a new session
        recordCommitted();
    }
    if (!result) {
        result_committed = outcome_unknown = commits && !qpg_commits_nothing(sql, false);
    }
    // a failed statement can also end a transaction that set the declared zone (ex: a failed commit)
    if (PQstatus(conn->get()) == CONNECTION_OK && conn->checkSessionTimeZone(xsink)) {
        return -1;
    }
    if (!result && (checkResultMoney(xsink) || checkResultUnknownTypes(xsink))) {
        return -1;
    }
    return result;
}

int QorePgsqlStatement::exec(const QoreString* str, const QoreListNode* args, ExceptionSink *xsink) {
    // convert string to required character encoding or copy
    std::unique_ptr<QoreString> qstr(str->convertEncoding(enc, xsink));
    if (!qstr.get())
        return -1;

    if (parse(qstr.get(), args, xsink)) {
        // binding a value can execute a query of the driver's own
        conn->markIfPartlyCommitted(xsink);
        return -1;
    }

    printd(5, "QorePgsqlStatement::exec() nParams: %d args: %p (len: %zu) sql: %s\n", nParams, args,
        args ? args->size() : 0, qstr->c_str());

    return execIntern(qstr->c_str(), xsink);
}

int QorePgsqlStatement::exec(const char* cmd, ExceptionSink *xsink, QpgTxControl tx_ctrl) {
    assert(!nParams && !paramTypes && !paramValues && !paramLengths && !paramFormats);
    return execIntern(cmd, xsink, tx_ctrl);
}

// filter out notices that are not errors
static void custom_notice_processor(void* ptr, const char* message) {
    QorePGConnection* pc = (QorePGConnection*)ptr;
    // Only print errors, not warnings
    if (strstr(message, "ERROR:") != nullptr) {
        // the message can name the connection's values, which are masked
        fprintf(stderr, "pgsql: %s", pc->redacted(message).c_str());
    }
}

// returns true if the libpq client library in use accepts the tcp_user_timeout connection parameter
static bool pgsql_libpq_has_tcp_user_timeout() {
#ifdef HAVE_PQLIBVERSION
    return PQlibVersion() >= PGSQL_TCP_USER_TIMEOUT_MIN_LIBPQ;
#else
    // PQlibVersion() was added in PostgreSQL 9.1, so this library predates tcp_user_timeout
    return false;
#endif
}

// returns true if the libpq client library in use accepts the gssencmode connection parameter
static bool pgsql_libpq_has_gssencmode() {
#ifdef HAVE_PQLIBVERSION
    return PQlibVersion() >= PGSQL_GSSENCMODE_MIN_LIBPQ;
#else
    return false;
#endif
}

struct PgsqlPinnedSockets::Entry {
#ifdef PGSQL_PINNED_SOCKETS
    //! the pinned path of the socket
    QoreDbiPinnedPath* pin = nullptr;
    //! the O_PATH descriptor of the socket file
    int sfd = -1;
    //! the private directory: its parent, a descriptor of it, and its name in the parent
    int parentfd = -1;
    int dirfd = -1;
    std::string name;
    //! the name of the link in the private directory
    std::string link;

    ~Entry() {
        if (dirfd >= 0) {
            // the link and the directory are removed if the directory is still the one created
            fchmod(dirfd, S_IRWXU);
            if (!link.empty()) {
                unlinkat(dirfd, link.c_str(), 0);
            }
            struct stat d, e;
            if (parentfd >= 0 && !fstat(dirfd, &d) && !fstatat(parentfd, name.c_str(), &e, AT_SYMLINK_NOFOLLOW)
                    && d.st_dev == e.st_dev && d.st_ino == e.st_ino) {
                unlinkat(parentfd, name.c_str(), AT_REMOVEDIR);
            }
            close(dirfd);
        }
        if (parentfd >= 0) {
            close(parentfd);
        }
        if (sfd >= 0) {
            close(sfd);
        }
        qore_dbi_pinned_path_free(pin);
    }
#endif
};

PgsqlPinnedSockets::~PgsqlPinnedSockets() {
    for (Entry* e : entries) {
        delete e;
    }
}

#ifdef PGSQL_PINNED_SOCKETS
int PgsqlPinnedSockets::add(Datasource* ds, const char* path, const std::string& port, std::string& host,
        ExceptionSink* xsink) {
    // the path is in the directory of the datasource's host, which is masked in messages
    std::string shown_path = path;
    qore_pgsql_redact::redact(shown_path, qore_pgsql_redact::get_secrets(ds->getUsername(), ds->getPassword(),
        ds->getDBName(), ds->getHostName(), ds->getPort()));
    std::unique_ptr<Entry> e(new Entry);
    e->pin = qore_dbi_pin_connect_path(ds, path, QSEC_READ | QSEC_WRITE, xsink);
    if (!e->pin) {
        return -1;
    }
    if (qore_dbi_pinned_path_dirfd(e->pin) == AT_FDCWD) {
        // not pinned: the directory given
        host = path;
        host.resize(host.rfind('/'));
        entries.push_back(e.release());
        return 0;
    }
    // the socket file itself, opened without following a link (O_PATH opens no file)
    e->sfd = qore_dbi_pinned_path_open(e->pin, nullptr, O_PATH, 0);
    struct stat sbuf;
    bool have_stat = e->sfd >= 0 && !fstat(e->sfd, &sbuf);
    if (!have_stat || !S_ISSOCK(sbuf.st_mode)) {
        if (have_stat ? S_ISLNK(sbuf.st_mode) : errno == ELOOP) {
            xsink->raiseException("FILESYSTEM-ACCESS-DENIED", "Access to '%s' denied: the path changed while it was "
                "checked", shown_path.c_str());
        } else if (have_stat) {
            xsink->raiseException("DBI:PGSQL:ERROR", "'%s' is not a UNIX socket", shown_path.c_str());
        } else {
            xsink->raiseErrnoException("DBI:PGSQL:ERROR", errno, "cannot connect to the UNIX socket '%s'",
                shown_path.c_str());
        }
        return -1;
    }

    // the private directory
    const char* tmp = getenv("TMPDIR");
    std::string parent = tmp && *tmp == '/' ? tmp : "/tmp";
    std::string tmpl = parent + "/qore-pgsql-XXXXXX";
    if (!mkdtemp(&tmpl[0])) {
        xsink->raiseErrnoException("DBI:PGSQL:ERROR", errno, "cannot create a directory in '%s' for the UNIX socket "
            "'%s'", parent.c_str(), shown_path.c_str());
        return -1;
    }
    e->name = tmpl.substr(parent.size() + 1);
    e->parentfd = open(parent.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (e->parentfd >= 0) {
        e->dirfd = openat(e->parentfd, e->name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    }
    if (e->dirfd < 0) {
        int err = errno;
        rmdir(tmpl.c_str());
        xsink->raiseErrnoException("DBI:PGSQL:ERROR", err, "cannot set up the directory '%s' for the UNIX socket "
            "'%s'", tmpl.c_str(), shown_path.c_str());
        return -1;
    }
    // the directory opened is the one created: a directory of this user that nobody else can use (mkdtemp() creates
    // it with the mode 0700 less the umask, which is set to 0700 here); its link count is not checked, as some file
    // systems (btrfs) report 1 for directories
    struct stat dbuf;
    if (fchmod(e->dirfd, S_IRWXU) || fstat(e->dirfd, &dbuf)) {
        xsink->raiseErrnoException("DBI:PGSQL:ERROR", errno, "cannot set up the directory '%s' for the UNIX socket "
            "'%s'", tmpl.c_str(), shown_path.c_str());
        return -1;
    }
    if (!S_ISDIR(dbuf.st_mode) || dbuf.st_uid != geteuid() || (dbuf.st_mode & 07777) != S_IRWXU) {
        xsink->raiseException("DBI:PGSQL:ERROR", "cannot set up the directory '%s' for the UNIX socket '%s': it "
            "changed after it was created", tmpl.c_str(), shown_path.c_str());
        return -1;
    }
    std::string target = "/proc/self/fd/" + std::to_string(e->sfd);
    std::string link = ".s.PGSQL." + port;
    if (symlinkat(target.c_str(), e->dirfd, link.c_str())) {
        xsink->raiseErrnoException("DBI:PGSQL:ERROR", errno, "cannot set up the directory '%s' for the UNIX socket "
            "'%s'", tmpl.c_str(), shown_path.c_str());
        return -1;
    }
    e->link = link;
    // nothing is added to or removed from the directory
    if (fchmod(e->dirfd, S_IRUSR | S_IXUSR)) {
        xsink->raiseErrnoException("DBI:PGSQL:ERROR", errno, "cannot set up the directory '%s' for the UNIX socket "
            "'%s'", tmpl.c_str(), shown_path.c_str());
        return -1;
    }
    host = "/proc/self/fd/" + std::to_string(e->dirfd);
    entries.push_back(e.get());
    e.release();
    return 0;
}
#endif

void QorePGConnection::initSecrets() {
    secrets = qore_pgsql_redact::get_secrets(ds->getUsername(), ds->getPassword(), ds->getDBName(),
        ds->getHostName(), ds->getPort());
}

// resolves the current user's home directory using the same rule as libpq's pqGetHomeDirectory():
// getenv("HOME") when set and non-empty, otherwise getpwuid_r(geteuid(), ...); ignores all errors
static std::string get_libpq_home_dir() {
    if (const char* home = getenv("HOME"); home && *home) {
        return home;
    }
#if !((defined _WIN32 || defined __WIN32__) && !defined __CYGWIN__)
    long bufsize = sysconf(_SC_GETPW_R_SIZE_MAX);
    if (bufsize <= 0) {
        bufsize = 16384;
    }
    std::vector<char> buf(static_cast<size_t>(bufsize));
    struct passwd pwd;
    struct passwd* res = nullptr;
    while (true) {
        int rc = getpwuid_r(geteuid(), &pwd, buf.data(), buf.size(), &res);
        if (rc == 0) {
            if (res && res->pw_dir && *res->pw_dir) {
                return res->pw_dir;
            }
            return "";
        }
        if (rc == ERANGE && buf.size() < 1024 * 1024) {
            buf.resize(buf.size() * 2);
            continue;
        }
        return "";
    }
#else
    return "";
#endif
}

void QorePGConnection::addConnectionSecrets() {
    // configured CA certificate path (unless it is the libpq keyword "system")
    if (!opt_sslrootcert.empty() && opt_sslrootcert != "system") {
        qore_pgsql_redact::add_path(secrets, opt_sslrootcert.c_str());
    }
    // PGSERVICEFILE, PGSERVICE, and PGSYSCONFDIR/pg_service.conf can appear in libpq service-file errors even if
    // PQconninfo() does not expose them
    if (const char* sf = getenv("PGSERVICEFILE"); sf && *sf) {
        qore_pgsql_redact::add_path(secrets, sf);
    }
    if (const char* svc = getenv("PGSERVICE"); svc && *svc) {
        qore_pgsql_redact::add_path(secrets, svc);
    }
    if (const char* sysconfdir = getenv("PGSYSCONFDIR"); sysconfdir && *sysconfdir) {
        qore_pgsql_redact::add_path(secrets, (std::string(sysconfdir) + "/pg_service.conf").c_str());
    }
    std::string home = get_libpq_home_dir();
    if (!home.empty()) {
        qore_pgsql_redact::add_path(secrets, (home + "/.pg_service.conf").c_str());
    }
    if (!pc) {
        qore_pgsql_redact::sort_secrets(secrets);
        return;
    }
    // the user name and the database that libpq used (ex: from PGUSER, or the system user name when none is
    // given), and a password from the environment or the password file; the host that libpq takes from its
    // defaults is not a value of the datasource and is not masked
    const char* v = PQuser(pc);
    if (v && *v) {
        qore_pgsql_redact::add_name(secrets, v);
    }
    v = PQdb(pc);
    if (v && *v) {
        qore_pgsql_redact::add_name(secrets, v);
    }
    qore_pgsql_redact::add_password(secrets, PQpass(pc));
    // file paths and service name that libpq resolved (from options, PG* env vars, service file, or defaults)
    // and can include in connection error or warning messages (qore#9897)
    bool has_sslrootcert = !opt_sslrootcert.empty();
    bool has_sslcert = false;
    bool has_sslkey = false;
    bool has_sslcrl = false;
    bool has_passfile = false;
    if (PQconninfoOption* ci = PQconninfo(pc)) {
        for (PQconninfoOption* opt = ci; opt->keyword; ++opt) {
            if (!opt->val || !*opt->val) {
                continue;
            }
            if (!strcmp(opt->keyword, "sslrootcert")) {
                has_sslrootcert = true;
                if (strcmp(opt->val, "system") != 0) {
                    qore_pgsql_redact::add_path(secrets, opt->val);
                }
            } else if (!strcmp(opt->keyword, "sslcert")) {
                has_sslcert = true;
                qore_pgsql_redact::add_path(secrets, opt->val);
            } else if (!strcmp(opt->keyword, "sslkey")) {
                has_sslkey = true;
                qore_pgsql_redact::add_path(secrets, opt->val);
                // a key of an OpenSSL engine is given as "engine:key"; libpq shows the two parts separately, so both
                // parts are masked
                if (const char* key = strchr(opt->val, ':')) {
                    qore_pgsql_redact::add_path(secrets, key + 1);
                }
            } else if (!strcmp(opt->keyword, "sslcrl")) {
                has_sslcrl = true;
                qore_pgsql_redact::add_path(secrets, opt->val);
            } else if (!strcmp(opt->keyword, "sslcrldir") || !strcmp(opt->keyword, "sslkeylogfile")) {
                qore_pgsql_redact::add_path(secrets, opt->val);
            } else if (!strcmp(opt->keyword, "passfile")) {
                has_passfile = true;
                qore_pgsql_redact::add_path(secrets, opt->val);
            } else if (!strcmp(opt->keyword, "servicefile") || !strcmp(opt->keyword, "service")) {
                qore_pgsql_redact::add_path(secrets, opt->val);
            }
        }
        PQconninfoFree(ci);
    }
    // when a TLS or password file option is not explicitly set, libpq falls back to paths under the user's home
    // directory (HOME, or getpwuid_r() when HOME is unset or empty) without storing the expanded path in
    // PQconninfo(pc); add those default paths so they are masked in libpq messages
    if (!home.empty() && (!has_sslrootcert || !has_sslcert || !has_sslkey || !has_sslcrl || !has_passfile)) {
        if (!has_sslrootcert) {
            qore_pgsql_redact::add_path(secrets, (home + "/.postgresql/root.crt").c_str());
        }
        if (!has_sslcert) {
            qore_pgsql_redact::add_path(secrets, (home + "/.postgresql/postgresql.crt").c_str());
        }
        if (!has_sslkey) {
            qore_pgsql_redact::add_path(secrets, (home + "/.postgresql/postgresql.key").c_str());
        }
        if (!has_sslcrl) {
            qore_pgsql_redact::add_path(secrets, (home + "/.postgresql/root.crl").c_str());
        }
        if (!has_passfile) {
            qore_pgsql_redact::add_path(secrets, (home + "/.pgpass").c_str());
        }
    }
    qore_pgsql_redact::sort_secrets(secrets);
}

QorePGConnection::QorePGConnection(Datasource* d, const char* str, bool host_values, ExceptionSink *xsink,
        PgsqlPinnedSockets&& pinned)
        : ds(d), pinned(std::move(pinned)), pc(nullptr), server_tz(currentTZ()),
            interval_has_day(false),
            integer_datetimes(false),
            numeric_support(OPT_NUM_DEFAULT) {
    // before anything can raise an error that names a connection value
    initSecrets();

    // resolve libpq connection options from the datasource configuration (falling back to defaults);
    // getOptionHash() returns the raw configured options and does not raise for unset options while
    // the datasource is being opened (Datasource::getOption() would)
    {
        ReferenceHolder<QoreHashNode> opths(d->getOptionHash(), xsink);
        if (opths) {
            QoreValue v = opths->getKeyValue(PGSQL_OPT_KEEPALIVES);
            if (!v.isNothing())
                opt_keepalives = v.getAsBool();
            v = opths->getKeyValue(PGSQL_OPT_KEEPALIVES_IDLE);
            if (!v.isNothing())
                opt_keepalives_idle = static_cast<int>(v.getAsBigInt());
            v = opths->getKeyValue(PGSQL_OPT_KEEPALIVES_INTERVAL);
            if (!v.isNothing())
                opt_keepalives_interval = static_cast<int>(v.getAsBigInt());
            v = opths->getKeyValue(PGSQL_OPT_KEEPALIVES_COUNT);
            if (!v.isNothing())
                opt_keepalives_count = static_cast<int>(v.getAsBigInt());
            v = opths->getKeyValue(PGSQL_OPT_TX_LOCK_TIMEOUT);
            if (!v.isNothing() && setOption(PGSQL_OPT_TX_LOCK_TIMEOUT, v, xsink)) {
                return;
            }
            v = opths->getKeyValue(PGSQL_OPT_QUERY_TIMEOUT);
            if (!v.isNothing() && setOption(PGSQL_OPT_QUERY_TIMEOUT, v, xsink)) {
                return;
            }
            v = opths->getKeyValue(PGSQL_OPT_MAX_RESPONSE_SIZE);
            if (!v.isNothing() && setOption(PGSQL_OPT_MAX_RESPONSE_SIZE, v, xsink)) {
                return;
            }
            v = opths->getKeyValue(PGSQL_OPT_STREAM_ROWS);
            if (!v.isNothing() && setOption(PGSQL_OPT_STREAM_ROWS, v, xsink)) {
                return;
            }
            v = opths->getKeyValue(PGSQL_OPT_CONNECT_TIMEOUT);
            if (!v.isNothing())
                opt_connect_timeout = static_cast<int>(v.getAsBigInt());
            v = opths->getKeyValue(PGSQL_OPT_TCP_USER_TIMEOUT);
            if (!v.isNothing()) {
                if (parseTcpUserTimeoutOption(v, opt_tcp_user_timeout, xsink)) {
                    return;
                }
                opt_tcp_user_timeout_set = true;
            }
            if (qore_pgsql_defaults::wants_no_process_defaults(*opths, opt_no_process_defaults, xsink)) {
                return;
            }
            v = opths->getKeyValue(PGSQL_OPT_APPLICATION_NAME);
            if (!v.isNothing()) {
                QoreStringValueHelper str(v);
                opt_application_name = str->c_str();
            }
            v = opths->getKeyValue(PGSQL_OPT_SSLMODE);
            if (!v.isNothing() && parseSslModeOption(v, opt_sslmode, xsink)) {
                return;
            }
            v = opths->getKeyValue(PGSQL_OPT_SSLROOTCERT);
            if (!v.isNothing() && parseSslRootCertOption(d, v, opt_sslrootcert, xsink)) {
                return;
            }
            // the declared zone is validated before connecting and set on the session once connected
            v = opths->getKeyValue(DBI_OPT_TIMEZONE);
            if (!v.isNothing()) {
                QoreStringValueHelper str(v);
                if (session_tz.parse(str->c_str(), xsink)) {
                    return;
                }
                session_tz_set = true;
            }
        }
    }
    // without the "timezone" option, the connection's zone is the zone of the calling Program, which is also set on
    // the session, so that the server converts date/time values in the same zone as the driver
    if (!session_tz_set && !session_tz.setFromZone(server_tz)) {
        session_tz_set = true;
        session_tz_implicit = true;
    }

    // apply the connection options to the conninfo; enabling TCP keepalives with an aggressive idle
    // time lets PostgreSQL promptly detect and reap backends orphaned by an unclean client exit
    // (without this, idle orphans persist until the OS keepalive default, often 2 hours, which can
    // exhaust max_connections)
    QoreString conninfo(str);
    conninfo.sprintf(" keepalives=%d", opt_keepalives ? 1 : 0);
    if (opt_keepalives) {
        if (opt_keepalives_idle > 0)
            conninfo.sprintf(" keepalives_idle=%d", opt_keepalives_idle);
        if (opt_keepalives_interval > 0)
            conninfo.sprintf(" keepalives_interval=%d", opt_keepalives_interval);
        if (opt_keepalives_count > 0)
            conninfo.sprintf(" keepalives_count=%d", opt_keepalives_count);
    }
    if (opt_connect_timeout > 0)
        conninfo.sprintf(" connect_timeout=%d", opt_connect_timeout);
    // bound the time transmitted data may remain unacknowledged (TCP_USER_TIMEOUT); keepalives only
    // probe idle connections, so without this a query in flight when the server's host disappears
    // silently (no RST) blocks until the kernel's retransmission limit (~15 minutes on Linux).
    // libpq accepts tcp_user_timeout only from PostgreSQL 12 and fails the connection with "invalid
    // connection option" otherwise, so the default is omitted with an older client library, while an
    // explicitly-set value is always passed so that libpq reports the problem
    if (opt_tcp_user_timeout > 0 && (opt_tcp_user_timeout_set || pgsql_libpq_has_tcp_user_timeout())) {
        conninfo.sprintf(" tcp_user_timeout=%d", opt_tcp_user_timeout);
    }
    // report an application_name to the server (visible in pg_stat_activity.application_name) so the
    // owning client/pool of each backend can be identified; libpq conninfo quoting requires the value
    // to be single-quoted with any embedded backslash or single-quote backslash-escaped
    if (!opt_application_name.empty()) {
        QoreString appname_esc;
        for (const char* p = opt_application_name.c_str(); *p; ++p) {
            if (*p == '\\' || *p == '\'')
                appname_esc.concat('\\');
            appname_esc.concat(*p);
        }
        conninfo.sprintf(" application_name='%s'", appname_esc.c_str());
    }
    // TLS options: appended after all other parameters so they override PGSSLMODE/PGSSLROOTCERT,
    // PGSERVICE, and any embedded connection-string parameters
    if (!opt_sslmode.empty()) {
        conninfo.sprintf(" sslmode='%s'", opt_sslmode.c_str());
        // With Kerberos credentials and a server offering GSSAPI encryption, libpq prefers GSSAPI
        // encryption over TLS even with sslmode=require or stricter, which would fail our PQsslInUse()
        // check below; disable GSSAPI encryption when TLS is required, as the libpq documentation advises
        // (qore#9958)
        if (sslModeRequiresTls(opt_sslmode) && pgsql_libpq_has_gssencmode()) {
            conninfo.concat(" gssencmode='disable'");
        }
    }
    if (!opt_sslrootcert.empty()) {
        QoreString cert_esc;
        for (const char* p = opt_sslrootcert.c_str(); *p; ++p) {
            if (*p == '\\' || *p == '\'') {
                cert_esc.concat('\\');
            }
            cert_esc.concat(*p);
        }
        conninfo.sprintf(" sslrootcert='%s'", cert_esc.c_str());
    }

    // libpq must find nothing to complete from the process
    if (!host_values && qore_pgsql_defaults::close_conninfo(conninfo, secrets, xsink)) {
        return;
    }

    pc = pgsql_connect_cancellable(conninfo.c_str(), opt_connect_timeout, xsink);
    // the values that libpq used, also from its environment or defaults, are masked in its messages too
    addConnectionSecrets();

    // Check if connection was interrupted or failed
    if (!pc || PQstatus(pc) != CONNECTION_OK) {
        if (!*xsink) {
            if (!host_values && pc && PQconnectionNeedsPassword(pc)) {
                xsink->raiseException("DBI:PGSQL:OPTION-ERROR", "the PostgreSQL server asks for a password, and the "
                    "connection has no 'pass' value, which must be given, as the connection cannot use the defaults "
                    "of the process");
                return;
            }
            doError(nullptr, xsink, true);
        }
        return;
    }

    // Defense-in-depth: verify that an sslmode requiring TLS was not lowered (for example by an
    // embedded connection-string URI in dbname) on a TCP connection; check the socket family directly so
    // abstract UNIX sockets ("@...") are recognized and host="/..." with hostaddr is still treated as TCP
    if (sslModeRequiresTls(opt_sslmode)) {
        bool is_unix_socket = false;
#if !((defined _WIN32 || defined __WIN32__) && !defined __CYGWIN__)
        int fd = PQsocket(pc);
        if (fd >= 0) {
            struct sockaddr_storage ss;
            socklen_t slen = sizeof(ss);
            if (getsockname(fd, reinterpret_cast<struct sockaddr*>(&ss), &slen) == 0 && ss.ss_family == AF_UNIX) {
                is_unix_socket = true;
            }
        }
#endif
        if (!is_unix_socket && !PQsslInUse(pc)) {
            PQfinish(pc);
            pc = nullptr;
            xsink->raiseException("DBI:PGSQL:ERROR", "TLS was required by option '%s=%s' but the connection is not "
                "encrypted", PGSQL_OPT_SSLMODE, opt_sslmode.c_str());
            return;
        }
    }

    const char* pstr;
    // get server version to encode/decode binary values properly
    int server_version = PQserverVersion(pc);
    //printd(5, "version: %d\n", server_version);
    interval_has_day = server_version >= 80100 ? true : false;
    pstr = PQparameterStatus(pc, "integer_datetimes");

    if (!pstr || !pstr[0]) {
        // encoding does not matter here; we are only getting an integer
        QorePgsqlStatement res(this, QCS_DEFAULT);
        integer_datetimes = res.checkIntegerDateTimes(xsink);
    } else {
        integer_datetimes = strcmp(pstr, "off");
    }

    if (PQsetClientEncoding(pc, ds->getDBEncoding())) {
        xsink->raiseException("DBI:PGSQL:ENCODING-ERROR", "invalid PostgreSQL encoding '%s'", ds->getDBEncoding());
    }

    PQsetNoticeProcessor(pc, custom_notice_processor, this);

    // set the connection's zone on the session, so that the server converts date/time values in the same zone as
    // the driver; the open fails if the server does not accept the zone of the "timezone" option, while a session
    // whose server does not know the Program's zone keeps the server's zone
    if (!*xsink && session_tz_set) {
        if (applySessionTimeZone(session_tz, xsink)) {
            if (!session_tz_implicit || !qpg_is_timezone_error(xsink)) {
                return;
            }
            xsink->clear();
            session_tz_set = false;
            session_tz_implicit = false;
        } else {
            server_tz = session_tz.zone;
        }
    }

    // Missing extension types are optional. Preserve a cancellation raised while querying the catalog.
    if (!*xsink) {
        discoverExtensionTypes(xsink);
    }
}

void QorePGConnection::discoverExtensionTypes(ExceptionSink* xsink) {
    const char* sql = "SELECT typname, oid, typarray FROM pg_type "
                      "WHERE typname IN ('vector', 'halfvec', 'sparsevec')";

    PGresult* res = execQuery(sql, 0, nullptr, nullptr, nullptr, nullptr, 0, xsink);
    if (!res) {
        return;
    }

    ExecStatusType rc = PQresultStatus(res);
    if (rc != PGRES_TUPLES_OK) {
        PQclear(res);
        return;
    }

    int nrows = PQntuples(res);
    for (int i = 0; i < nrows; ++i) {
        const char* typname = PQgetvalue(res, i, 0);
        Oid oid = (Oid)atoi(PQgetvalue(res, i, 1));
        Oid typarray = (Oid)atoi(PQgetvalue(res, i, 2));

        if (!strcmp(typname, "vector")) {
            vector_oid = oid;
            vector_array_oid = typarray;
        } else if (!strcmp(typname, "halfvec")) {
            halfvec_oid = oid;
            halfvec_array_oid = typarray;
        } else if (!strcmp(typname, "sparsevec")) {
            sparsevec_oid = oid;
            sparsevec_array_oid = typarray;
        }
    }
    PQclear(res);
}

Oid QorePGConnection::resolveExtensionTypeName(const char* type_name) const {
    if (!strcmp(type_name, "vector")) {
        return vector_oid;
    }
    if (!strcmp(type_name, "halfvec")) {
        return halfvec_oid;
    }
    if (!strcmp(type_name, "sparsevec")) {
        return sparsevec_oid;
    }
    return 0;
}

Oid QorePGConnection::getExtensionArrayOid(Oid scalar_oid) const {
    if (scalar_oid && scalar_oid == vector_oid) {
        return vector_array_oid;
    }
    if (scalar_oid && scalar_oid == halfvec_oid) {
        return halfvec_array_oid;
    }
    if (scalar_oid && scalar_oid == sparsevec_oid) {
        return sparsevec_array_oid;
    }
    return 0;
}

qore_pg_data_func_t QorePGConnection::getExtensionDataFunc(Oid oid) const {
    if (oid && oid == vector_oid) {
        return qpg_data_vector;
    }
    if (oid && oid == halfvec_oid) {
        return qpg_data_halfvec;
    }
    if (oid && oid == sparsevec_oid) {
        return qpg_data_sparsevec;
    }
    return nullptr;
}

bool QorePGConnection::getExtensionArrayDataFunc(Oid oid, int& element_oid,
        qore_pg_data_func_t& func) const {
    if (oid && oid == vector_array_oid) {
        element_oid = vector_oid;
        func = qpg_data_vector;
        return true;
    }
    if (oid && oid == halfvec_array_oid) {
        element_oid = halfvec_oid;
        func = qpg_data_halfvec;
        return true;
    }
    if (oid && oid == sparsevec_array_oid) {
        element_oid = sparsevec_oid;
        func = qpg_data_sparsevec;
        return true;
    }
    return false;
}

QorePGConnection::~QorePGConnection() {
    if (active_stream) {
        active_stream->detachStream();
        active_stream = nullptr;
    }
#ifdef QDBI_METHOD_BULK_LOAD_BEGIN
    if (bulk_copy) {
        ExceptionSink xsink;
        bulkLoadEnd(false, &xsink);
    }
#endif
    if (pc)
        PQfinish(pc);
}

int QorePGConnection::setTimeZoneOption(const char* value, ExceptionSink* xsink) {
    QorePGTimeZoneSpec spec;
    if (spec.parse(value, xsink)) {
        return -1;
    }
    // the value set when the connection was opened is set again by the DBI layer right after opening
    if (!session_tz_set || !spec.sameAs(session_tz)) {
        if (applySessionTimeZone(spec, xsink)) {
            return -1;
        }
    }
    session_tz = spec;
    session_tz_set = true;
    session_tz_implicit = false;
    server_tz = spec.zone;
    return 0;
}

int QorePGConnection::restoreSession(ExceptionSink* xsink) {
    if (PQsetClientEncoding(pc, ds->getDBEncoding())) {
        QoreStringNode* desc = new QoreStringNode;
        desc->sprintf("cannot set the client encoding to '%s' after reconnecting: %s", ds->getDBEncoding(),
            redacted(PQerrorMessage(pc)).c_str());
        desc->chomp();
        xsink->raiseException("DBI:PGSQL:ENCODING-ERROR", desc);
        return -1;
    }
    if (!session_tz_set) {
        return 0;
    }
    // A lost-transaction exception can already be pending. Only errors from restoring the zone belong here.
    ExceptionSink zone_error;
    if (applySessionTimeZone(session_tz, &zone_error)) {
        if (!session_tz_implicit || !qpg_is_timezone_error(&zone_error)) {
            xsink->assimilate(zone_error);
            return -1;
        }
        // the server accepted the Program's zone when the connection was opened; a server that does not know it
        // any more keeps its own zone
        zone_error.clear();
    }
    return 0;
}

int QorePGConnection::applySessionTimeZone(const QorePGTimeZoneSpec& spec, ExceptionSink* xsink) {
    std::string sql;
    if (spec.getSql(*this, pc, sql, xsink)) {
        return -1;
    }
    if (qore_check_cancel(xsink)) {
        return -1;
    }
    std::unique_ptr<PGresult, decltype(&PQclear)> res(execCommand(sql.c_str(), xsink), PQclear);
    if (*xsink) {
        return -1;
    }
    if (PQresultStatus(res.get()) != PGRES_COMMAND_OK) {
        // a connection lost with a transaction open is the loss of the transaction, not a time zone error (qore#9602)
        if (raiseIfLostInTransaction(res.get(), xsink)) {
            return -1;
        }
        std::string err = getRedactedErrorMessage(res.get());
        size_t start = (!err.compare(0, 8, "ERROR:  ") || !err.compare(0, 8, "FATAL:  ")) ? 8 : 0;
        QoreStringNode* desc = new QoreStringNode;
        desc->sprintf("cannot set the session time zone to '%s': %s", spec.name.c_str(), err.c_str() + start);
        desc->chomp();
        xsink->raiseException("DBI:PGSQL:TIMEZONE-ERROR", desc);
        return -1;
    }
    const char* reported = PQparameterStatus(pc, "TimeZone");
    session_tz_reported = reported ? reported : "";
    // PostgreSQL reverts a SET made in a transaction that is rolled back
    session_tz_in_trans = PQtransactionStatus(pc) != PQTRANS_IDLE;
    return 0;
}

// returns true if the server has no transaction open on the connection: then COMMIT and ROLLBACK are no-ops, which
// PostgreSQL refuses with a warning that it writes to its log.  A datasource ends its transaction even when no
// statement of it started one on the server, as after a select through an SQLStatement, which takes the transaction
// lock without sending BEGIN.  A connection in an unknown state is not idle, so that a lost connection is still
// detected when the transaction is ended.
static bool qpg_server_idle(PGconn* pc) {
    return pc && PQtransactionStatus(pc) == PQTRANS_IDLE;
}

namespace {
//! a commit or a rollback ends the datasource's transaction, also if it fails, and what was recorded for it with it
class QpgTransactionEnd {
public:
    QpgTransactionEnd(bool& tx_lost, bool& tx_partly_committed) : tx_lost(tx_lost),
            tx_partly_committed(tx_partly_committed) {
    }

    ~QpgTransactionEnd() {
        tx_lost = false;
        tx_partly_committed = false;
    }

    QpgTransactionEnd(const QpgTransactionEnd&) = delete;
    QpgTransactionEnd& operator=(const QpgTransactionEnd&) = delete;

private:
    bool& tx_lost;
    bool& tx_partly_committed;
};
}

int QorePGConnection::commit(ExceptionSink *xsink) {
    QpgTransactionEnd tx_end(tx_lost, tx_partly_committed);
    if (tx_lost) {
        // the transaction was lost with its session and the loss has been reported; its statements are gone, and the
        // new session is idle, which must not look like a commit that succeeded (qore#9575)
        doLostConnectionError(true, nullptr, xsink);
        return -1;
    }
    if (active_stream) {
        if (materializeActiveStream(xsink)) {
            return -1;
        }
    }
    if (qpg_server_idle(pc)) {
        return 0;
    }
    QorePgsqlStatement res(this, ds->getQoreEncoding());
    return res.exec("commit", xsink, QpgTxControl::Commit);
}

void QorePGConnection::resetConnection() {
    if (active_stream) {
        active_stream->detachStream();
        active_stream = nullptr;
    }
    last_status = PQTRANS_UNKNOWN;
#ifdef _QORE_HAS_CANCELLABLE_POLL
    if (limit_wait) {
        // PQreset() waits for the server without a limit
        if (!PQresetStart(pc)) {
            return;
        }
        const int64 deadline = q_clock_getmicros_monotonic() / 1000 + QpgWaitLimit::Ms;
        ExceptionSink wait_xsink;
        PostgresPollingStatusType st = PGRES_POLLING_WRITING;
        while (st != PGRES_POLLING_OK && st != PGRES_POLLING_FAILED) {
            if (pgsql_wait_socket(PQsocket(pc), st == PGRES_POLLING_READING ? POLLIN : POLLOUT, deadline,
                &wait_xsink) <= 0) {
                // the connection cannot be used; its owner closes it, and opens another one
                wait_xsink.clear();
                PQfinish(pc);
                pc = nullptr;
                return;
            }
            st = PQresetPoll(pc);
        }
        rememberStatus();
        return;
    }
#endif
    PQreset(pc);
    rememberStatus();
}

int QorePGConnection::endLostTransaction(ExceptionSink* xsink) {
    tx_lost = false;
    if (!pc || PQstatus(pc) != CONNECTION_BAD) {
        return 0;
    }
    if (checkReconnect(xsink)) {
        return -1;
    }
    resetConnection();
    if (PQstatus(pc) == CONNECTION_OK) {
        return restoreSession(xsink);
    }
    return 0;
}

int QorePGConnection::rollback(ExceptionSink *xsink) {
    QpgWaitLimit wait_limit(limit_wait);
    QpgTransactionEnd tx_end(tx_lost, tx_partly_committed);
    // the loss of a transaction is reported once, by the statement that found it; rolling it back then ends it
    // without a second error, and the idle new session needs no ROLLBACK
    if (endLostTransaction(xsink)) {
        markIfPartlyCommitted(xsink);
        return -1;
    }
    if (active_stream) {
        abortActiveStream(active_stream);
    }
    if (qpg_server_idle(pc)) {
        return 0;
    }
    QorePgsqlStatement res(this, ds->getQoreEncoding());
    return res.exec("rollback", xsink, QpgTxControl::Rollback);
}

int QorePGConnection::begin_transaction(ExceptionSink *xsink) {
    QpgWaitLimit wait_limit(limit_wait);
    PGTransactionStatusType status = PQtransactionStatus(pc);
    if (status == PQTRANS_INTRANS || status == PQTRANS_INERROR) {
        // starting the transaction of the datasource again is a no-op: PostgreSQL refuses BEGIN in an open (or failed)
        // transaction with a warning, which it writes to its log
        if (ds->isInTransaction() || ds->activeTransaction()) {
            return 0;
        }
        // the datasource does not know this transaction (it was started with SQL, or a commit or rollback did not end
        // it): whoever starts a transaction now must not continue and commit the work of somebody else
        if (!rollback(xsink)) {
            xsink->raiseException("DBI:PGSQL:TRANSACTION-ERROR", "cannot start a transaction: the connection had a "
                "transaction open that was not started by the datasource; it has been rolled back");
        }
        return -1;
    }
    // a connection in an unknown state still sends BEGIN, so that a lost connection is detected and handled when the
    // transaction is started
    if (!ds->isInTransaction() && !ds->activeTransaction()) {
        // the datasource starts another transaction: one that was lost was none of the datasource (ex: started with SQL
        // through a select method), which cannot end it, as commit() and rollback() start a transaction first in this
        // state
        if (tx_lost && endLostTransaction(xsink)) {
            return -1;
        }
    }
    QorePgsqlStatement res(this, ds->getQoreEncoding());
    // BEGIN before any statement in the transaction stays retryable on a dropped idle connection;
    // when already in an active transaction, in_trans prevents retry in execIntern() (qore#9575)
    if (!opt_tx_lock_timeout) {
        return res.exec("begin", xsink);
    }
    char sql[sizeof("SET LOCAL lock_timeout = 2147483647")];
    snprintf(sql, sizeof(sql), "SET LOCAL lock_timeout = %d", opt_tx_lock_timeout);

    // A C++ exception bypasses the datasource's return-code based cleanup. If even rollback
    // fails, QorePGAbortGuard must close the connection before anyone can reuse it.
    auto undo = [this, xsink]() noexcept {
        try {
            ExceptionSink cleanup;
            if (rollback(&cleanup)) {
                abort_pending = true;
            }
            xsink->assimilate(cleanup);
        } catch (...) {
            abort_pending = true;
        }
    };
    try {
        if (res.exec("begin", xsink)) {
            return -1;
        }
        // Only BEGIN can be retried on a fresh session. Never replay SET LOCAL outside its transaction.
        QorePgsqlStatement setting(this, ds->getQoreEncoding());
        if (setting.exec(sql, xsink, QpgTxControl::Other)) {
            undo();
            return -1;
        }
    } catch (...) {
        undo();
        throw;
    }
    return 0;
}

QoreListNode* QorePGConnection::selectRows(const QoreString* qstr, const QoreListNode* args, ExceptionSink *xsink) {
    QorePgsqlStatement res(this, ds->getQoreEncoding());
    res.setSelectMethod();
    if (res.exec(qstr, args, xsink))
        return NULL;

    QorePgsqlStatement::ResultGuard guard(res, xsink);
    return res.getOutputList(xsink);
}

#ifdef QDBI_METHOD_SELECT_TYPED
QoreValue QorePGConnection::selectRowsTyped(const QoreString* qstr, const QoreListNode* args, ExceptionSink* xsink) {
    QorePgsqlStatement res(this, ds->getQoreEncoding());
    res.setSelectMethod();
    if (res.exec(qstr, args, xsink)) {
        return QoreValue();
    }

    QorePgsqlStatement::ResultGuard guard(res, xsink);
    ReferenceHolder<QoreListNode> rows(res.getOutputList(xsink), xsink);
    if (*xsink || !rows) {
        return QoreValue();
    }

    ReferenceHolder<QoreHashNode> desc(res.describe(xsink), xsink);
    if (*xsink) {
        return QoreValue();
    }

    QoreListNode* rv = qore_dbi_make_typed_select_rows_result(ds, *rows, *desc, xsink);
    return rv ? QoreValue(rv) : QoreValue();
}
#endif

QoreHashNode* QorePGConnection::selectRow(const QoreString* qstr, const QoreListNode* args, ExceptionSink *xsink) {
    QorePgsqlStatement res(this, ds->getQoreEncoding());
    res.setSelectMethod();
    if (res.exec(qstr, args, xsink))
        return NULL;

    QorePgsqlStatement::ResultGuard guard(res, xsink);
    return res.getSingleRow(xsink);
}

QoreValue QorePGConnection::select(const QoreString* qstr, const QoreListNode* args, ExceptionSink *xsink) {
    QorePgsqlStatement res(this, ds->getQoreEncoding());
    res.setSelectMethod();
    if (res.exec(qstr, args, xsink))
        return QoreValue();

    QorePgsqlStatement::ResultGuard guard(res, xsink);
    if (res.hasResultData())
        return res.getOutputHash(xsink, true);

    return res.rowsAffected();
}

#ifdef QDBI_METHOD_SELECT_TYPED
QoreValue QorePGConnection::selectTyped(const QoreString* qstr, const QoreListNode* args, ExceptionSink* xsink) {
    QorePgsqlStatement res(this, ds->getQoreEncoding());
    res.setSelectMethod();
    if (res.exec(qstr, args, xsink)) {
        return QoreValue();
    }

    QorePgsqlStatement::ResultGuard guard(res, xsink);
    if (!res.hasResultData()) {
        return res.rowsAffected();
    }

    ReferenceHolder<QoreHashNode> columns(res.getOutputHash(xsink, true), xsink);
    if (*xsink || !columns) {
        return QoreValue();
    }

    ReferenceHolder<QoreHashNode> desc(res.describe(xsink), xsink);
    if (*xsink) {
        return QoreValue();
    }

    QoreHashNode* rv = qore_dbi_make_typed_select_result(ds, *columns, *desc, xsink);
    return rv ? QoreValue(rv) : QoreValue();
}
#endif

#ifdef QDBI_METHOD_SELECT_COLUMNAR
QoreColumnarResult* QorePGConnection::selectColumnar(const QoreString* qstr, const QoreListNode* args,
        ExceptionSink* xsink) {
    QorePgsqlStatement res(this, ds->getQoreEncoding());
    res.setSelectMethod();
    if (res.exec(qstr, args, xsink)) {
        return nullptr;
    }

    QorePgsqlStatement::ResultGuard guard(res, xsink);
    if (!res.hasResultData()) {
        xsink->raiseException("COLUMNAR-RESULT-ERROR",
            "Datasource::selectColumnar() requires an SQL statement returning result columns");
        return nullptr;
    }

    return res.getOutputColumnar(xsink, true);
}
#endif

// static
bool QorePGConnection::isCopyFromStdin(const QoreString* qstr) {
    const char* p = qstr->c_str();
    // skip leading whitespace
    while (*p && isspace(*p)) {
        ++p;
    }
    // check for "COPY" (case-insensitive)
    if (strncasecmp(p, "copy", 4) != 0) {
        return false;
    }
    p += 4;
    if (!isspace(*p)) {
        return false;
    }
    // search for "FROM" and "STDIN" (case-insensitive)
    bool found_from = false;
    bool found_stdin = false;
    while (*p) {
        if (isspace(*p)) {
            ++p;
            continue;
        }
        if (!found_from && strncasecmp(p, "from", 4) == 0 && (isspace(p[4]) || p[4] == '\0')) {
            found_from = true;
            p += 4;
            continue;
        }
        if (found_from && strncasecmp(p, "stdin", 5) == 0 && (isspace(p[5]) || p[5] == '\0' || p[5] == ';')) {
            found_stdin = true;
            break;
        }
        // skip the current token
        while (*p && !isspace(*p)) {
            ++p;
        }
    }
    return found_from && found_stdin;
}

// Helper: escape a string value for COPY text format
static int appendCopyEscapedString(QoreString& buf, const char* p, size_t len, ExceptionSink* xsink) {
    for (size_t i = 0; i < len; ++i) {
        if (i && !(i % 100) && qore_check_cancel(xsink, "pgsql COPY string escaping")) {
            return -1;
        }
        switch (p[i]) {
            case '\\':
                buf.concat("\\\\");
                break;
            case '\t':
                buf.concat("\\t");
                break;
            case '\n':
                buf.concat("\\n");
                break;
            case '\r':
                buf.concat("\\r");
                break;
            default:
                buf.concat(p[i]);
                break;
        }
    }
    return 0;
}

// Helper: format a binary value as hex for COPY text format
static int appendCopyBinaryHex(QoreString& buf, const BinaryNode* b, ExceptionSink* xsink) {
    buf.concat("\\\\x");
    const unsigned char* p = (const unsigned char*)b->getPtr();
    for (size_t i = 0; i < b->size(); ++i) {
        if (i && !(i % 100) && qore_check_cancel(xsink, "pgsql COPY binary encoding")) {
            return -1;
        }
        buf.sprintf("%02x", p[i]);
    }
    return 0;
}

//! appends one Qore value in PostgreSQL COPY text format
/** @return 0 for success, -1 when conversion failed and an exception is present in \a xsink
*/
static int appendCopyValue(QoreString& buf, QoreValue value, const QoreEncoding* enc,
        const AbstractQoreZoneInfo* tz, ExceptionSink* xsink) {
    if (value.isNullOrNothing()) {
        buf.concat("\\N");
        return 0;
    }

    switch (value.getType()) {
        case NT_INT:
            buf.sprintf("%lld", value.getAsBigInt());
            break;

        case NT_FLOAT:
            buf.sprintf("%.17g", value.getAsFloat());
            break;

        case NT_NUMBER: {
            QoreString tmp;
            value.get<const QoreNumberNode>()->getStringRepresentation(tmp);
            buf.concat(tmp.c_str());
            break;
        }

        case NT_BOOLEAN:
            buf.concat(value.getAsBool() ? "t" : "f");
            break;

        case NT_STRING: {
            QoreStringValueHelper str(value);
            TempEncodingHelper tmp(*str, enc, xsink);
            if (!tmp) {
                return -1;
            }
            if (appendCopyEscapedString(buf, tmp->c_str(), tmp->strlen(), xsink)) {
                return -1;
            }
            break;
        }

        case NT_DATE: {
            const DateTimeNode* d = value.get<const DateTimeNode>();
            QoreString tmp;
            if (d->isRelative()) {
                // Use PostgreSQL-readable ISO duration syntax, not Qore's display representation.
                d->format(tmp, "IF");
            } else {
                // COPY into a plain timestamp ignores the ISO offset. Render in the datasource's
                // zone, as for untyped bound dates, so COPY stores the same local wall time.
                DateTime local(*d);
                local.setZone(tz);
                local.format(tmp, "IF");
            }
            buf.concat(tmp.c_str());
            break;
        }

        case NT_BINARY:
            if (appendCopyBinaryHex(buf, value.get<const BinaryNode>(), xsink)) {
                return -1;
            }
            break;

        default: {
            QoreStringValueHelper str(value, enc, xsink);
            if (*xsink) {
                return -1;
            }
            if (appendCopyEscapedString(buf, str->c_str(), str->strlen(), xsink)) {
                return -1;
            }
            break;
        }
    }
    return 0;
}

#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
//! report COPY progress on byte boundaries rather than per row
/** so that the reporting cost does not scale with the row count when rows are narrow
*/
static const int64 copy_stream_report_bytes = 65536;

//! reports a bounded \c COPY stream to the datasource mutation observer
/** The \c COPY payload is serialized by the caller and only byte counts are retained for reporting;
    the payload is never buffered merely to measure it.  The legacy SQL path sends one row at a time,
    while the driver-neutral native path sends one BulkSqlUtil block at a time.

    Normal paths report the stream end boundary explicitly so observer errors can propagate to the
    caller.  The destructor is a final backstop, and the started flag guarantees exactly one terminal
    boundary on every path.

    @since pgsql 3.4
*/
class QorePGCopyStreamHelper {
public:
    DLLLOCAL QorePGCopyStreamHelper(Datasource* ds, bool enabled = true) : ds(ds),
            active(enabled && ds->sqlMutationObserverActive()) {
    }

    DLLLOCAL ~QorePGCopyStreamHelper() {
        if (started) {
            // Normal paths finish explicitly so observer failures can be propagated.  This is only
            // a last-resort backstop for connection teardown or unexpected C++ unwinding.
            ExceptionSink xsink;
            ds->reportMutationStreamEnd(consumed, false, &xsink);
        }
    }

    //! reports the start of the stream
    /** @return 0 to continue, -1 if the consumer rejected the stream, in which case an exception has
        been raised and no data may be sent
    */
    DLLLOCAL int begin(ExceptionSink* xsink) {
        if (!active) {
            return 0;
        }
        // the size of the payload is not known before it is serialized, so 0 is reported here; the
        // core then falls back to the "max_growth_bytes" value of the producer's declaration, if any
        if (ds->reportMutationStreamBegin(0, xsink)) {
            return -1;
        }
        started = true;
        return 0;
    }

    //! accounts for a row that has been sent and reports progress when the interval has elapsed
    /** @return 0 to continue, -1 if the consumer stopped the stream, in which case an exception has
        been raised and the stream must be aborted
    */
    DLLLOCAL int addBytes(size_t bytes, ExceptionSink* xsink) {
        if (!started) {
            return 0;
        }
        consumed += (int64)bytes;
        if (consumed - reported < copy_stream_report_bytes) {
            return 0;
        }
        reported = consumed;
        if (ds->reportMutationStreamProgress(consumed, xsink)) {
            ok = false;
            return -1;
        }
        return 0;
    }

    //! marks the stream as failed; the end boundary reports the failure
    DLLLOCAL void setError() {
        ok = false;
    }

    //! reports the terminal boundary exactly once
    DLLLOCAL int finish(bool success, ExceptionSink* xsink) {
        if (!started) {
            return 0;
        }
        started = false;
        ok = ok && success;
        return ds->reportMutationStreamEnd(consumed, ok, xsink);
    }

private:
    Datasource* ds;
    //! true if a mutation observer wants stream events
    bool active;
    //! true once the start boundary has been delivered
    bool started = false;
    //! false if the stream did not complete successfully
    bool ok = true;
    //! total bytes sent to the server
    int64 consumed = 0;
    //! total bytes reported to the observer so far
    int64 reported = 0;
};
#endif

// A synchronous COPY operation can block on either direction of the socket. Once CopyDone
// has been flushed the result can be drained after a cancellation, just as for a query.
class PgsqlCopyIo {
public:
    PgsqlCopyIo(QorePGConnection& conn_owner, PGconn*& conn, int timeout_ms, ExceptionSink* xsink)
        : owner(conn_owner), pc(conn)
#ifdef _QORE_HAS_CANCELLABLE_POLL
        , timeout(timeout_ms), deadline(timeout ? q_clock_getmicros_monotonic() / 1000 + timeout : -1),
        restore(pc && !PQisnonblocking(pc))
#else
        , cancel(pc)
#endif
    {
        if (!pc) {
            if (!*xsink) {
                xsink->raiseException("DBI:PGSQL:CONNECTION-ERROR", "the PostgreSQL COPY session was closed");
            }
            return;
        }
#ifdef _QORE_HAS_CANCELLABLE_POLL
        if (restore && PQsetnonblocking(pc, 1)) {
            fail("setting nonblocking COPY mode", xsink);
        }
#endif
    }

    ~PgsqlCopyIo() {
#ifdef _QORE_HAS_CANCELLABLE_POLL
        if (pc && restore) {
            PQsetnonblocking(pc, 0);
        }
#endif
    }

    bool write(const char* data, int size, ExceptionSink* xsink) {
        return put(data, size, false, xsink);
    }

    bool flush(ExceptionSink* xsink) {
#ifdef _QORE_HAS_CANCELLABLE_POLL
        while (pc) {
            int rc = PQflush(pc);
            if (!rc) {
                return true;
            }
            if (rc < 0) {
                return fail("flushing COPY", xsink);
            }
            if (!wait(POLLIN | POLLOUT, false, xsink)) {
                return false;
            }
        }
        return false;
#else
        return pc != nullptr;
#endif
    }

    PGresult* finish(const char* reason, ExceptionSink* xsink) {
        if (!put(reason, 0, true, xsink) || !flush(xsink)) {
            return nullptr;
        }
        std::unique_ptr<PGresult, decltype(&PQclear)> first(nullptr, PQclear);
        for (;;) {
#ifdef _QORE_HAS_CANCELLABLE_POLL
            while (PQisBusy(pc)) {
                if (!wait(POLLIN, true, xsink)) {
                    return nullptr;
                }
            }
#endif
            PGresult* result = PQgetResult(pc);
            if (!result) {
                owner.rememberStatus();
                return first.release();
            }
#ifdef _QORE_HAS_CANCELLABLE_POLL
            if (pgsql_copy_result(PQresultStatus(result))) {
                PQclear(result);
                fail("unexpected COPY command in the result stream", xsink);
                return nullptr;
            }
#endif
            if (!first) {
                first.reset(result);
            } else {
                PQclear(result);
            }
        }
    }

    // The error that rejected a row or the observer's admission decision is already on
    // the caller's sink. End the protocol with an independent bounded cleanup wait.
    bool abort(ExceptionSink* xsink) {
        if (!pc) {
            return false;
        }
        ExceptionSink cleanup;
#ifdef _QORE_HAS_CANCELLABLE_POLL
        QoreCancelDeferralHelper defer;
        deadline = q_clock_getmicros_monotonic() / 1000 + 1000;
#endif
        PGresult* result = finish("cancelled by the COPY caller", &cleanup);
        bool drained = result != nullptr && !cleanup;
        PQclear(result);
        if (!drained && !*xsink) {
            if (cleanup) {
                xsink->assimilate(cleanup);
            } else {
                xsink->raiseException("DBI:PGSQL:COPY-ERROR", "PostgreSQL did not finish the aborted COPY");
            }
        }
        cleanup.clear();
        return drained;
    }

private:
    //! the connection, which masks its values in libpq messages
    QorePGConnection& owner;
    PGconn*& pc;
#ifdef _QORE_HAS_CANCELLABLE_POLL
    int timeout;
    int64 deadline;
    bool restore;

    bool wait(short events, bool end_flushed, ExceptionSink* xsink) {
        int rc = pgsql_wait_socket(PQsocket(pc), events, deadline, xsink);
        if (rc > 0) {
            if ((rc & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) && !PQconsumeInput(pc)) {
                return fail("reading COPY response", xsink);
            }
            return true;
        }
        if (!*xsink) {
            if (!rc) {
                xsink->raiseException("DBI:PGSQL:QUERY-TIMEOUT", "PostgreSQL COPY exceeded %d milliseconds", timeout);
            } else {
                xsink->raiseErrnoException("DBI:PGSQL:COPY-ERROR", errno, "waiting for PostgreSQL COPY");
            }
        }
        if (!pgsql_interrupt_query(pc, end_flushed)) {
            PQfinish(pc);
            pc = nullptr;
        }
        return false;
    }
#else
    QorePGCancelHelper cancel;
#endif

    bool fail(const char* operation, ExceptionSink* xsink) {
        if (!*xsink) {
            xsink->raiseException("DBI:PGSQL:COPY-ERROR", "%s failed: %s", operation,
                owner.redacted(PQerrorMessage(pc)).c_str());
        }
        PQfinish(pc);
        pc = nullptr;
        return false;
    }

    bool put(const char* data, int size, bool end, ExceptionSink* xsink) {
        while (pc) {
            int rc = end ? PQputCopyEnd(pc, data) : PQputCopyData(pc, data, size);
            if (rc == 1) {
                return true;
            }
            if (rc < 0) {
                return fail(end ? "ending COPY" : "writing COPY data", xsink);
            }
            // libpq accepted none of this message. Flush earlier output before retrying it.
            if (!flush(xsink)) {
                return false;
            }
        }
        return false;
    }
};

#ifdef QDBI_METHOD_BULK_LOAD_BEGIN
//! persistent state for the driver-neutral native bulk-load protocol
class QorePGBulkCopyState {
public:
    DLLLOCAL QorePGBulkCopyState(Datasource* ds, size_t columns, bool stream_bounds)
            : columns(columns)
#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
            , stream(ds, stream_bounds)
#endif
    {
    }

    size_t columns;
    //! the end of the COPY commits it
    bool commits = false;
#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
    QorePGCopyStreamHelper stream;
#endif
};

//! validates a native COPY row block and returns its logical row count
static int64 qpgBulkCopyRowCount(const QoreHashNode* rows, size_t expected_columns, ExceptionSink* xsink) {
    if (rows->size() != expected_columns) {
        xsink->raiseException("DBI:PGSQL:COPY-ERROR", "native COPY row block has %zu columns; expected %zu",
            rows->size(), expected_columns);
        return -1;
    }

    int64 count = -1;
    size_t column = 0;
    ConstHashIterator hi(rows);
    while (hi.next()) {
        if (column && !(column % 100) && qore_check_cancel(xsink, "pgsql native COPY row validation")) {
            return -1;
        }
        QoreValue value = hi.get();
        if (value.getType() == NT_LIST) {
            int64 size = value.get<const QoreListNode>()->size();
            if (count < 0) {
                count = size;
            } else if (count != size) {
                xsink->raiseException("DBI:PGSQL:COPY-ERROR", "native COPY column '%s' has " QLLD
                    " rows; expected " QLLD, hi.getKey(), size, count);
                return -1;
            }
        }
        ++column;
    }
    return count < 0 ? 1 : count;
}

int QorePGConnection::bulkLoadBegin(const QoreString* table, const QoreListNode* columns,
        const QoreHashNode* options, ExceptionSink* xsink) {
    if (bulk_copy) {
        xsink->raiseException("DBI:PGSQL:COPY-ERROR", "native COPY is already active");
        return -1;
    }
    // a lost transaction is ended by the caller first: the COPY would run on the new session and be committed (#9575)
    if (refuseIfTransactionLost(xsink)) {
        return -1;
    }

    bool stream_bounds = true;
    if (options) {
        QoreValue value = options->getKeyValue("stream_bounds");
        if (!value.isNothing()) {
            if (value.getType() != NT_BOOLEAN) {
                xsink->raiseException("DBI:PGSQL:COPY-ERROR", "native COPY option 'stream_bounds' must be "
                    "boolean");
                return -1;
            }
            stream_bounds = value.getAsBool();
        }
    }

    QoreString query("COPY ");
    query.concat(table->c_str(), table->size());
    query.concat(" (");
    size_t column = 0;
    ConstListIterator li(columns);
    while (li.next()) {
        if (column && !(column % 100) && qore_check_cancel(xsink, "pgsql native COPY column rendering")) {
            return -1;
        }
        QoreValue value = li.getValue();
        if (value.getType() != NT_STRING) {
            xsink->raiseException("DBI:PGSQL:COPY-ERROR", "native COPY column %d has type '%s'; expected "
                "string", static_cast<int>(column + 1), value.getTypeName());
            return -1;
        }
        if (column) {
            query.concat(", ");
        }
        // note: column names are short enough to be held in inline short string storage (ex:
        // "id"), which has no QoreStringNode, so the data helper must be used to read the bytes
        QoreStringDataHelper name(value);
        query.concat(name.c_str(), name.size());
        ++column;
    }
    query.concat(") FROM STDIN");

    std::unique_ptr<QoreString> encoded(query.convertEncoding(ds->getQoreEncoding(), xsink));
    if (!encoded || qore_check_cancel(xsink, "pgsql native COPY begin")) {
        return -1;
    }

    if (active_stream && materializeActiveStream(xsink)) {
        return -1;
    }

    const bool commits = statementCommits();
    PGresult* result = execCommand(encoded->c_str(), xsink);
    if (*xsink) {
        return -1;
    }
    if (!result) {
        xsink->raiseException("DBI:PGSQL:COPY-ERROR", "PQexec() returned NULL for native COPY");
        return -1;
    }
    ExecStatusType status = PQresultStatus(result);
    if (status != PGRES_COPY_IN) {
        if (!raiseIfLostInTransaction(result, xsink)) {
            doError(result, xsink);
        }
        PQclear(result);
        return -1;
    }
    PQclear(result);

    std::unique_ptr<QorePGBulkCopyState> state(new QorePGBulkCopyState(ds, column, stream_bounds));
    state->commits = commits;
#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
    if (state->stream.begin(xsink)) {
        PgsqlCopyIo io(*this, pc, opt_query_timeout, xsink);
        io.abort(xsink);
        return -1;
    }
#endif
    bulk_copy = state.release();
    return 0;
}

int QorePGConnection::bulkLoadRows(const QoreHashNode* rows, ExceptionSink* xsink) {
    if (!bulk_copy) {
        xsink->raiseException("DBI:PGSQL:COPY-ERROR", "no native COPY operation is active");
        return -1;
    }

    int64 row_count = qpgBulkCopyRowCount(rows, bulk_copy->columns, xsink);
    if (*xsink || row_count < 0) {
        return -1;
    }
    if (!row_count) {
        return 0;
    }

    size_t num_columns = bulk_copy->columns;
    std::vector<const QoreListNode*> column_lists(num_columns);
    std::vector<bool> column_is_list(num_columns);
    std::vector<QoreValue> column_scalars(num_columns);
    {
        ConstHashIterator hi(rows);
        size_t column = 0;
        while (hi.next()) {
            if (column && !(column % 100)
                && qore_check_cancel(xsink, "pgsql native COPY column collection")) {
                return -1;
            }
            QoreValue value = hi.get();
            if (value.getType() == NT_LIST) {
                column_lists[column] = value.get<const QoreListNode>();
                column_is_list[column] = true;
            } else {
                column_scalars[column] = value;
                column_is_list[column] = false;
            }
            ++column;
        }
    }

    const QoreEncoding* enc = ds->getQoreEncoding();
    QoreString block;
    QoreString row;
    for (int64 i = 0; i < row_count; ++i) {
        if (i && !(i % 100) && qore_check_cancel(xsink, "pgsql native COPY row serialization")) {
            return -1;
        }
        row.clear();
        for (size_t column = 0; column < num_columns; ++column) {
            if (column && !(column % 100)
                && qore_check_cancel(xsink, "pgsql native COPY value serialization")) {
                return -1;
            }
            if (column) {
                row.concat('\t');
            }
            QoreValue value = column_is_list[column]
                ? column_lists[column]->retrieveEntry(i)
                : column_scalars[column];
            if (appendCopyValue(row, value, enc, getTZ(), xsink)) {
                return -1;
            }
        }
        row.concat('\n');
        block.concat(row.c_str(), row.size());
    }

    if (block.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        xsink->raiseException("DBI:PGSQL:COPY-ERROR", "native COPY block has %zu bytes; libpq accepts at most "
            "%d bytes per block", block.size(), std::numeric_limits<int>::max());
        return -1;
    }

    PgsqlCopyIo io(*this, pc, opt_query_timeout, xsink);
    if (!io.write(block.c_str(), static_cast<int>(block.size()), xsink) || !io.flush(xsink)) {
        return -1;
    }

#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
    if (bulk_copy->stream.addBytes(block.size(), xsink)) {
        return -1;
    }
#endif
    return 0;
}

int QorePGConnection::bulkLoadEnd(bool success, ExceptionSink* xsink) {
    if (!bulk_copy) {
        xsink->raiseException("DBI:PGSQL:COPY-ERROR", "no native COPY operation is active");
        return -1;
    }

    // Clear connection ownership first so callbacks, cleanup errors, or connection teardown cannot
    // attempt to end the same protocol session twice.
    std::unique_ptr<QorePGBulkCopyState> state(bulk_copy);
    bulk_copy = nullptr;

    bool cleanup_ok = true;
    if (pc) {
        PgsqlCopyIo io(*this, pc, opt_query_timeout, xsink);
        if (success) {
            bool committed = false;
            std::unique_ptr<PGresult, decltype(&PQclear)> result(io.finish(nullptr, xsink), PQclear);
            if (!result || PQresultStatus(result.get()) != PGRES_COMMAND_OK) {
                cleanup_ok = false;
                if (!*xsink) {
                    doError(result.get(), xsink);
                }
                // without an answer from the server, the COPY can have been committed
                if (state->commits && (!result || !pc || PQstatus(pc) != CONNECTION_OK)) {
                    markCommitOutcomeUnknown(xsink);
                    committed = true;
                }
            } else {
                committed = state->commits;
            }
            // autocommit can have been switched off since the load began, and then the datasource has no transaction
            if (committed && datasourceInTransaction()) {
                setPartlyCommitted();
            }
        } else {
            cleanup_ok = io.abort(xsink);
        }
    } else if (success) {
        xsink->raiseException("DBI:PGSQL:CONNECTION-ERROR", "the PostgreSQL COPY session was closed");
        cleanup_ok = false;
    }

#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
    if (state->stream.finish(success && cleanup_ok, xsink)) {
        cleanup_ok = false;
    }
#endif
    return cleanup_ok && !*xsink ? 0 : -1;
}
#endif

QoreValue QorePGConnection::copyFromStdin(const QoreString* qstr, const QoreListNode* args, ExceptionSink* xsink) {
    // a lost transaction is ended by the caller first: the COPY would run on the new session and be committed (#9575)
    if (refuseIfTransactionLost(xsink)) {
        return QoreValue();
    }
    if (!args || args->empty()) {
        xsink->raiseException("DBI:PGSQL:COPY-ERROR", "COPY FROM STDIN requires a hash-of-lists argument "
            "with the data to copy");
        return QoreValue();
    }

    // get the data hash from the first argument
    QoreValue v = args->retrieveEntry(0);
    if (v.getType() != NT_HASH) {
        xsink->raiseException("DBI:PGSQL:COPY-ERROR", "COPY FROM STDIN requires a hash-of-lists argument; "
            "got type '%s'", v.getTypeName());
        return QoreValue();
    }

    const QoreHashNode* data = v.get<const QoreHashNode>();
    if (!data->size()) {
        return 0;
    }

    // determine number of rows from first list
    int num_cols = (int)data->size();
    int num_rows = 0;
    {
        ConstHashIterator hi(data);
        if (hi.next()) {
            QoreValue fv = hi.get();
            if (fv.getType() == NT_LIST) {
                num_rows = (int)fv.get<const QoreListNode>()->size();
            } else {
                num_rows = 1;
            }
        }
    }

    if (!num_rows) {
        return 0;
    }

    // convert SQL to the connection encoding
    std::unique_ptr<QoreString> sql(qstr->convertEncoding(ds->getQoreEncoding(), xsink));
    if (!sql.get()) {
        return QoreValue();
    }

    // Check for interrupt before COPY execution
    if (qore_check_cancel(xsink)) {
        return QoreValue();
    }

    if (active_stream && materializeActiveStream(xsink)) {
        return QoreValue();
    }

    // Execute the COPY command
    const bool commits = statementCommits();
    PGresult* res = execCommand(sql->c_str(), xsink);
    if (*xsink) {
        return QoreValue();
    }

    if (!res) {
        xsink->raiseException("DBI:PGSQL:COPY-ERROR", "PQexec() returned NULL for COPY command");
        return QoreValue();
    }

    ExecStatusType rc = PQresultStatus(res);
    if (rc != PGRES_COPY_IN) {
        if (!raiseIfLostInTransaction(res, xsink)) {
            doError(res, xsink);
        }
        PQclear(res);
        return QoreValue();
    }
    PQclear(res);
    res = nullptr;
    PgsqlCopyIo io(*this, pc, opt_query_timeout, xsink);
    if (*xsink) {
        return QoreValue();
    }

#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
    // the server is now in COPY IN mode; report the bounded stream to the datasource mutation
    // observer, if any, so that a consumer can account for or stop the write while it streams
    QorePGCopyStreamHelper csh(ds);
    if (csh.begin(xsink)) {
        // the consumer rejected the stream: end the COPY without sending any data
        io.abort(xsink);
        return QoreValue();
    }
#endif

    const QoreEncoding* enc = ds->getQoreEncoding();

    // collect column lists for iteration
    std::vector<const QoreListNode*> col_lists(num_cols);
    std::vector<bool> col_is_list(num_cols);
    std::vector<QoreValue> col_scalars(num_cols);
    {
        ConstHashIterator hi(data);
        int idx = 0;
        while (hi.next()) {
            QoreValue cv = hi.get();
            if (cv.getType() == NT_LIST) {
                col_lists[idx] = cv.get<const QoreListNode>();
                col_is_list[idx] = true;
            } else {
                col_scalars[idx] = cv;
                col_is_list[idx] = false;
            }
            ++idx;
        }
    }

    // send data rows
    bool error = false;
    QoreString row_buf;
    {
        for (int i = 0; i < num_rows; ++i) {
            // check for interrupt periodically
            if ((i % 100) == 0 && qore_check_cancel(xsink)) {
                error = true;
                break;
            }

            row_buf.clear();

            for (int j = 0; j < num_cols; ++j) {
                if (j && !(j % 100) && qore_check_cancel(xsink)) {
                    error = true;
                    break;
                }
                if (j > 0) {
                    row_buf.concat('\t');
                }

                QoreValue cell;
                if (col_is_list[j]) {
                    cell = col_lists[j]->retrieveEntry(i);
                } else {
                    cell = col_scalars[j];
                }

                if (appendCopyValue(row_buf, cell, enc, getTZ(), xsink)) {
                    error = true;
                    break;
                }
            }

            if (error) {
                break;
            }

            row_buf.concat('\n');

            if (row_buf.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
                error = true;
                xsink->raiseException("DBI:PGSQL:COPY-ERROR", "COPY row has %zu bytes; libpq accepts at "
                    "most %d bytes per call", row_buf.size(),
                    std::numeric_limits<int>::max());
                break;
            }

            if (!io.write(row_buf.c_str(), static_cast<int>(row_buf.size()), xsink)) {
                error = true;
                break;
            }

#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
            // report the bytes sent so far; the consumer can stop a stream that has exceeded what it
            // will admit
            if (csh.addBytes(row_buf.strlen(), xsink)) {
                error = true;
                break;
            }
#endif
        }
    }

#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
    if (error) {
        csh.setError();
    }
#endif

    if (error) {
        io.abort(xsink);
#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
        csh.finish(false, xsink);
#endif
        return QoreValue();
    }

    PGresult* end_res = io.finish(nullptr, xsink);
    if (!end_res) {
#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
        csh.setError();
#endif
        if (!*xsink) {
            xsink->raiseException("DBI:PGSQL:COPY-ERROR", "PQgetResult() returned NULL after COPY");
        }
        // without an answer from the server, the COPY can have been committed
        if (commits) {
            markCommitOutcomeUnknown(xsink);
            setPartlyCommitted();
        }
#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
        csh.finish(false, xsink);
#endif
        return QoreValue();
    }

    rc = PQresultStatus(end_res);
    if (rc != PGRES_COMMAND_OK) {
#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
        csh.setError();
#endif
        doError(end_res, xsink);
        PQclear(end_res);
        // libpq makes an error result as well when the connection is lost
        if (commits && (!pc || PQstatus(pc) != CONNECTION_OK)) {
            markCommitOutcomeUnknown(xsink);
            setPartlyCommitted();
        }
#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
        csh.finish(false, xsink);
#endif
        return QoreValue();
    }

    if (commits) {
        setPartlyCommitted();
    }
    int rows = atoi(PQcmdTuples(end_res));
    PQclear(end_res);
#ifdef QORE_PGSQL_HAVE_SQL_MUTATION_OBSERVER
    if (csh.finish(true, xsink)) {
        return QoreValue();
    }
#endif
    return rows;
}

QoreValue QorePGConnection::exec(const QoreString* qstr, const QoreListNode* args, ExceptionSink *xsink) {
    // check for COPY ... FROM STDIN pattern
    if (isCopyFromStdin(qstr)) {
        // read before the COPY: code of an observer can close the connection, which deletes this object
        const bool partly_committed = partlyCommitted();
        ValueHolder rv(copyFromStdin(qstr, args, xsink), xsink);
        if (partly_committed) {
            markCommitOutcomeUnknown(xsink);
        }
        return *xsink ? QoreValue() : rv.release();
    }

    QorePgsqlStatement res(this, ds->getQoreEncoding());
    if (res.exec(qstr, args, xsink))
        return QoreValue();

    QorePgsqlStatement::ResultGuard guard(res, xsink);
    if (res.hasResultData())
        return res.getOutputHash(xsink);

    return res.rowsAffected();
}

QoreValue QorePGConnection::execRaw(const QoreString* qstr, ExceptionSink *xsink) {
    QorePgsqlStatement res(this, ds->getQoreEncoding());
    // convert string to required character encoding or copy
    std::unique_ptr<QoreString> ccstr(qstr->convertEncoding(ds->getQoreEncoding(), xsink));

    if (!ccstr) {
        markIfPartlyCommitted(xsink);
        return QoreValue();
    }
    if (res.exec(ccstr->c_str(), xsink))
        return QoreValue();

    QorePgsqlStatement::ResultGuard guard(res, xsink);
    if (res.hasResultData())
        return res.getOutputHash(xsink);

    return res.rowsAffected();
}

int QorePGConnection::get_server_version() const {
    return PQserverVersion(pc);
}

int QorePGConnection::checkStandbyReadOnly(const PGresult* res, ExceptionSink* xsink) {
    if (!res || !pc || PQstatus(pc) != CONNECTION_OK) {
        return 0;
    }
    const char* sql_state = PQresultErrorField(res, PG_DIAG_SQLSTATE);
    if (!sql_state || strcmp(sql_state, "25006")) {
        return 0;
    }
    // reported by servers since PostgreSQL 14 at connection time and whenever it changes
    const char* standby = PQparameterStatus(pc, "in_hot_standby");
    if (!standby || strcmp(standby, "on")) {
        return 0;
    }
    printd(5, "QorePGConnection::checkStandbyReadOnly() this: %p a write was refused by a hot standby; "
        "reconnecting\n", this);
    // the transaction ends with the session, as when the connection is lost in a transaction: the caller is told
    // so, and restarts it on the new connection
    if (wasInTransaction(serverInTransaction())) {
        doLostConnectionError(true, res, xsink);
        tx_lost = true;
    }
    // the sandbox must allow the reconnect; when it is refused, no connection is made, and the connection is aborted
    // when the driver call ends
    if (checkReconnect(xsink)) {
        return -1;
    }
    resetConnection();
    // a new session has the server's default client encoding and zone; set the connection's own before anything
    // else runs, as after any reconnection
    if (PQstatus(pc) == CONNECTION_OK) {
        return restoreSession(xsink);
    }
    // the next statement finds the connection lost and reconnects then
    return 0;
}

// There is no public SQLSTATE accessor for PGconn. In verbose mode libpq
// inserts "XXXXX: " after the severity and appends the server location.
// Extract the code before masking (a connection value can overlap it), and
// present the same masked diagnostic as in default mode.
std::string QorePGConnection::getLoginMessage(std::string& state) const {
    std::string message = PQerrorMessage(pc);
#ifdef _QORE_HAS_CANCELLABLE_POLL
    // An SSL retry can produce more than one diagnostic for the same login.
    size_t pos = 0;
    while (pos < message.size()) {
        size_t end = message.find('\n', pos);
        if (end == std::string::npos) {
            end = message.size();
        }
        size_t sep = message.find(":  ", pos);
        if (sep < end) {
            size_t code = sep + 3;
            // Only the primary line has a severity. Later attempts start with
            // libpq's endpoint prefix followed by ": " and the severity.
            // A DETAIL or HINT can itself start with an apparent code.
            bool primary = !pos || message.find(": ", pos) < sep;
            if (primary && code + 7 <= end && !message.compare(code + 5, 2, ": ")
                    && message.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ", code) == code + 5) {
                state.assign(message, code, 5);
                message.erase(code, 7);
                end -= 7;
            } else if (!message.compare(pos, 11, "LOCATION:  ")) {
                message.erase(pos, end - pos + 1);
                continue;
            }
        }
        pos = end + 1;
    }
#endif
    redact(message);
    return message;
}

QoreHashNode* QorePGConnection::getExceptionArg(const PGresult *res, ExceptionSink *xsink) const {
    QoreHashNode* arg = new QoreHashNode(autoTypeInfo);
    if (res) {
        // The caller should not free the result directly (char* results).
        // It will be freed when the associated PGresult handle is passed to PQclear.
        const char* sql_state = PQresultErrorField(res, PG_DIAG_SQLSTATE);
        const char* sql_diag = PQresultErrorField(res, PG_DIAG_MESSAGE_PRIMARY);
        arg->setKeyValue("alterr", new QoreStringNode(sql_state), xsink);
        // the message can name the connection's values, which are masked
        arg->setKeyValue("alterr_diag", new QoreStringNode(redacted(sql_diag).c_str()), xsink);
    } else {
        // ensure that alterr key is always presented
        arg->setKeyValue("alterr", new QoreStringNode(""), xsink);
    }

    return arg;
}

int QorePGConnection::checkReconnect(ExceptionSink* xsink) {
#ifdef QORE_HAS_DBI_CHECK_RECONNECT
    if (abort_pending) {
        // a reconnect was refused in this driver call already, and the connection is aborted when the call ends
        if (!*xsink) {
            xsink->raiseException("DBI:PGSQL:CONNECTION-ERROR", "the reconnect of the PostgreSQL connection was "
                "refused by the sandbox; the connection is closed and is checked again when it is reopened");
        }
        return -1;
    }
    // the check is made with a sink of its own: the operation can have raised an exception already (ex: the loss
    // of the transaction), which the check must not take as its own refusal
    ExceptionSink check_xsink;
    if (qore_dbi_check_reconnect(ds, &check_xsink)) {
        abort_pending = true;
        if (!check_xsink) {
            // a refusal without an exception of its own is a refusal all the same
            xsink->raiseException("DBI:PGSQL:CONNECTION-ERROR", "the reconnect of the PostgreSQL connection was "
                "refused by the sandbox");
        } else {
            xsink->assimilate(check_xsink);
        }
        return -1;
    }
#endif
    return 0;
}

void QorePGConnection::doLostConnectionError(bool in_trans, const PGresult* res, ExceptionSink* xsink) const {
    QoreHashNode* arg = getExceptionArg(res, xsink);
    if (partlyCommitted()) {
        arg->setKeyValue(PGSQL_COMMIT_OUTCOME_UNKNOWN, true, xsink);
    }
    xsink->raiseExceptionArg("DBI:PGSQL:CONNECTION-ERROR", arg, in_trans
        ? "connection to PostgreSQL database server lost while in a transaction; transaction has been lost"
        : "connection to PostgreSQL database server lost while not in a transaction");
}

void QorePGConnection::doLostCommitError(bool prepare, const PGresult* res, ExceptionSink* xsink) const {
    xsink->raiseExceptionArg("DBI:PGSQL:CONNECTION-ERROR", getExceptionArg(res, xsink), prepare
        ? "connection to PostgreSQL database server lost during PREPARE TRANSACTION; it is unknown whether the "
            "transaction was prepared"
        : "connection to PostgreSQL database server lost during commit; transaction commit outcome is unknown");
}

void QorePGConnection::doRefusedCommitError(bool prepare, const PGresult* res, ExceptionSink* xsink) const {
    xsink->raiseExceptionArg("DBI:PGSQL:COMMIT-ERROR", getExceptionArg(res, xsink), prepare
        ? "the server rolled the transaction back instead of preparing it, as a statement of the transaction had "
            "failed; repeat the whole transaction"
        : "the server rolled the transaction back instead of committing it, as a statement of the transaction had "
            "failed; none of its work was stored: repeat the whole transaction");
}

void QorePGConnection::markCommitOutcomeUnknown(ExceptionSink* xsink) {
    if (!xsink->isException()) {
        return;
    }
    // takes the exceptions out of the sink; there are none if the thread is only exiting
    ReferenceHolder<QoreHashNode> info(xsink->getExceptionInfo(), xsink);
    for (const QoreHashNode* ex = *info; ex; ex = ex->getKeyValue("next").get<const QoreHashNode>()) {
        QoreValue old = ex->getKeyValue("arg");
        // a new hash, as the type of the old one can refuse the key
        ReferenceHolder<QoreHashNode> arg(new QoreHashNode(autoTypeInfo), xsink);
        if (old.getType() == NT_HASH) {
            arg->merge(old.get<const QoreHashNode>(), nullptr);
        } else if (old) {
            arg->setKeyValue("arg", old.refSelf(), nullptr);
        }
        arg->setKeyValue(PGSQL_COMMIT_OUTCOME_UNKNOWN, true, nullptr);
        QoreStringValueHelper err(ex->getKeyValue("err"));
        QoreStringValueHelper desc(ex->getKeyValue("desc"));
        xsink->raiseException(new QoreStringNode(**err), new QoreStringNode(**desc), arg.release());
    }
}

int QorePgsqlPreparedStatement::prepare(const QoreString& n_sql, const QoreListNode* args, bool n_parse,
        ExceptionSink* xsink) {
    assert(!sql);
    // create copy of string and convert encoding if necessary
    sql = n_sql.convertEncoding(enc, xsink);
    if (*xsink) {
        return -1;
    }

    if (args) {
        targs = args->listRefSelf();
    }

    do_parse = n_parse;

    return 0;
}

int QorePgsqlPreparedStatement::bind(const QoreListNode &l, ExceptionSink *xsink) {
    if (bargs) {
        bargs->deref(xsink);
        bargs = nullptr;
        if (*xsink)
            return -1;
    }

    bargs = l.listRefSelf();
    return 0;
}

int QorePgsqlPreparedStatement::bindValues(QorePgsqlPreparedStatement& target, QoreString& text,
        ExceptionSink* xsink) const {
    // the arguments of prepare() give the values of the %d and %s markers, which are written into the text, and those
    // of the placeholders unless bind() gave them
    if (!bargs) {
        return target.parse(&text, targs, xsink);
    }
    if (target.parse(&text, targs, bargs, xsink)) {
        return -1;
    }
    // bind() gives the values of the placeholders only, and a value more is not sent to the server; in a text with %d
    // or %s markers a value more is refused, as a program that gave the values of these markers with bind() would
    // otherwise lose them without a word (their values are given with prepare())
    if (target.text_markers && bargs->size() > static_cast<size_t>(target.nParams)) {
        xsink->raiseException("DBI:PGSQL:BIND-ERROR", "%d value%s bound for %d placeholder%s; the values of %%d and "
            "%%s markers are given with prepare()", static_cast<int>(bargs->size()),
            bargs->size() == 1 ? " was" : "s were", target.nParams, target.nParams == 1 ? "" : "s");
        return -1;
    }
    return 0;
}

// Use the unnamed statement so there is no server-side name to manage. The next parse replaces it.
// Both requests use the same timeout, cancellation and transaction tracking as an ordinary query.
int QorePgsqlPreparedStatement::execDescribe(ExceptionSink* xsink) {
    // parse() rewrites markers and collects parameters. A failed describe leaves the original statement
    // open, so keep both the SQL and the parameter buffers local to this attempt.
    QoreString text(*sql);
    QorePgsqlPreparedStatement attempt(conn->getDs());
    if (do_parse && bindValues(attempt, text, xsink)) {
        return -1;
    }
    using Request = QorePGConnection::Request;
    for (Request request : {Request::Prepare, Request::Describe}) {
        std::unique_ptr<PGresult, decltype(&PQclear)> result(conn->execQuery(text.c_str(), attempt.nParams,
            attempt.paramTypes, nullptr, nullptr, nullptr, 0, xsink, request), PQclear);
        if (*xsink || conn->raiseIfLostInTransaction(result.get(), xsink) || conn->checkResult(result.get(), xsink)) {
            return -1;
        }
        if (request == Request::Describe) {
            res = result.release();
        }
    }
    return 0;
}

int QorePgsqlPreparedStatement::exec(ExceptionSink* xsink) {
    if (stream_active) {
        conn->closeActiveStream(this, stream_in_tx);
        stream_active = false;
    }
    stream_error = false;
    stream_dropped_rows = false;
    stream_error_msg.clear();
    stream_received_bytes = 0;
    stream_total_rows = 0;
    crow = -1;

    // the result and the parameters of the last execution
    QorePgsqlStatement::reset();

    // each execution parses a copy of the SQL text and binds all of its placeholders, so that a failed parse or bind
    // leaves neither a half-parsed text nor parameters of its own for the next execution
    QoreString text;
    if (do_parse) {
        text = *sql;
        if (bindValues(*this, text, xsink)) {
            QorePgsqlStatement::reset();
            conn->markIfPartlyCommitted(xsink);
            return -1;
        }
    }

    return execIntern(do_parse ? text.c_str() : sql->c_str(), xsink, QpgTxControl::None,
        conn->getStreamRows() > 0 ? this : nullptr);
}

//! returns the description of the exception, or the given text if there is no exception with a description
static std::string get_exception_desc(ExceptionSink* xsink, const char* fallback_msg) {
    QoreValue desc = *xsink ? xsink->getExceptionDesc() : QoreValue();
    return desc.getType() == NT_STRING ? QoreStringValueHelper(desc)->c_str() : fallback_msg;
}

int QorePgsqlPreparedStatement::pullNextStreamChunk(bool append_to_res, ExceptionSink* xsink) {
    if (!stream_active) {
        return 0;
    }
    auto fail_abort = [this, xsink](const char* fallback_msg) -> int {
        if (conn->get() && PQtransactionStatus(conn->get()) == PQTRANS_ACTIVE) {
            conn->abortActiveStream(this);
        } else {
            conn->finishActiveStream(this);
        }
        stream_active = false;
        stream_error = true;
        stream_error_msg = get_exception_desc(xsink, fallback_msg);
        return -1;
    };
    if (*xsink) {
        return fail_abort("error reading PostgreSQL stream");
    }
    const int64 max_bytes = conn->getMaxResponseSize();
    for (;;) {
        PGresult* r = conn->getNextStreamResult(xsink);
        if (*xsink) {
            if (r) {
                PQclear(r);
            }
            return fail_abort("error reading PostgreSQL stream");
        }
        if (!r) {
            stream_active = false;
            conn->finishActiveStream(this);
            return 0;
        }
        ExecStatusType status = PQresultStatus(r);
        if (qpg_is_chunk_status(status)) {
            stream_received_bytes += qpg_result_bytes(r);
            if (max_bytes > 0 && stream_received_bytes > static_cast<uint64_t>(max_bytes)) {
                PQclear(r);
                QoreStringMaker msg("PostgreSQL query result size exceeded max_response_size limit of %lld bytes",
                    static_cast<long long>(max_bytes));
                xsink->raiseException("DBI:PGSQL:RESPONSE-SIZE-ERROR", "%s", msg.c_str());
                return fail_abort(msg.c_str());
            }
            int nr = PQntuples(r);
            {
                // libpq chunked mode may attach cmdStatus/cmdTuples to the final partial PGRES_TUPLES_CHUNK
                const char* ct = PQcmdTuples(r);
                if (ct && *ct) {
                    cmd_tuples = atoi(ct);
                }
            }
            if (nr == 0) {
                PQclear(r);
                continue;
            }
            if (nr > INT_MAX - stream_total_rows) {
                PQclear(r);
                xsink->raiseException("DBI:PGSQL:STREAM-ERROR",
                    "PostgreSQL streaming statement exceeded maximum row count");
                return fail_abort("PostgreSQL streaming statement exceeded maximum row count");
            }
            stream_total_rows += nr;
            if (!append_to_res) {
                if (res) {
                    if (PQntuples(res) > 0) {
                        stream_dropped_rows = true;
                    }
                    PQclear(res);
                }
                res = r;
                return 1;
            }
            // Append rows into a single collected PGRES_TUPLES_OK PGresult (qore#10298 point D)
            std::unique_ptr<PGresult, decltype(&PQclear)> collected(nullptr, PQclear);
            if (res && PQresultStatus(res) == PGRES_TUPLES_OK) {
                collected.reset(res);
                res = nullptr;
            } else if (res) {
                collected.reset(qpg_copy_result_slice(res, 0));
                if (!collected) {
                    PQclear(r);
                    xsink->raiseException("DBI:PGSQL:MEMORY-ERROR",
                        "out of memory collecting PostgreSQL query result");
                    return fail_abort("out of memory collecting PostgreSQL query result");
                }
                PQclear(res);
                res = nullptr;
            }
            if (!qpg_append_result_rows(collected, r)) {
                PQclear(r);
                res = collected.release();
                xsink->raiseException("DBI:PGSQL:MEMORY-ERROR",
                    "out of memory collecting PostgreSQL query result");
                return fail_abort("out of memory collecting PostgreSQL query result");
            }
            PQclear(r);
            res = collected.release();
            return 1;
        }
        if (status == PGRES_TUPLES_OK) {
            stream_received_bytes += qpg_result_bytes(r);
            if (max_bytes > 0 && stream_received_bytes > static_cast<uint64_t>(max_bytes)) {
                PQclear(r);
                QoreStringMaker msg("PostgreSQL query result size exceeded max_response_size limit of %lld bytes",
                    static_cast<long long>(max_bytes));
                xsink->raiseException("DBI:PGSQL:RESPONSE-SIZE-ERROR", "%s", msg.c_str());
                return fail_abort(msg.c_str());
            }
            const char* ct = PQcmdTuples(r);
            int final_cmd_tuples = (ct && *ct) ? atoi(ct) : (cmd_tuples >= 0 ? cmd_tuples : 0);
            PGresult* trailing_err = conn->drainStreamRemaining(xsink);
            if (*xsink) {
                PQclear(r);
                if (trailing_err) {
                    PQclear(trailing_err);
                }
                return fail_abort("error draining PostgreSQL stream");
            }
            conn->finishActiveStream(this);
            stream_active = false;
            if (trailing_err) {
                PQclear(r);
                const char* em = PQresultErrorMessage(trailing_err);
                stream_error = true;
                stream_error_msg = em ? em : "PostgreSQL stream error";
                conn->checkClearResult(false, trailing_err, xsink);
                return -1;
            }
            cmd_tuples = final_cmd_tuples;
            if (!append_to_res) {
                if (res) {
                    if (PQntuples(res) > 0) {
                        stream_dropped_rows = true;
                    }
                    PQclear(res);
                }
                res = r;
            } else {
                // Ensure res is a PGRES_TUPLES_OK result (required by checkResultMoney / checkResultUnknownTypes)
                if (res && PQresultStatus(res) != PGRES_TUPLES_OK) {
                    PGresult* copy = qpg_copy_result_slice(res, 0);
                    if (!copy) {
                        PQclear(r);
                        stream_error = true;
                        stream_error_msg = "out of memory collecting PostgreSQL query result";
                        xsink->raiseException("DBI:PGSQL:MEMORY-ERROR", "%s", stream_error_msg.c_str());
                        return -1;
                    }
                    PQclear(res);
                    res = copy;
                } else if (!res) {
                    res = r;
                    r = nullptr;
                }
                if (r) {
                    PQclear(r);
                }
            }
            if (conn->get() && PQstatus(conn->get()) == CONNECTION_OK && conn->checkSessionTimeZone(xsink)) {
                stream_error = true;
                stream_error_msg = get_exception_desc(xsink, "error checking PostgreSQL session time zone");
                return -1;
            }
            return 0;
        }
        if (status == PGRES_FATAL_ERROR) {
            const char* em = PQresultErrorMessage(r);
            stream_error = true;
            stream_error_msg = em ? em : "PostgreSQL stream error";
            conn->checkClearResult(false, r, xsink);
            // Non-blocking drain respecting query-timeout / cancel while preserving the server error on xsink
            ExceptionSink drain_xsink;
            PGresult* extra = conn->drainStreamRemaining(&drain_xsink);
            if (extra) {
                PQclear(extra);
            }
            drain_xsink.clear();
            if (conn->get() && PQtransactionStatus(conn->get()) == PQTRANS_ACTIVE) {
                conn->abortActiveStream(this);
            } else {
                conn->finishActiveStream(this);
            }
            stream_active = false;
            return -1;
        }
        // Unexpected non-tuple status: drain and finish
        PQclear(r);
        PGresult* extra = conn->drainStreamRemaining(xsink);
        if (extra) {
            PQclear(extra);
        }
        if (*xsink) {
            return fail_abort("error draining PostgreSQL stream");
        }
        conn->finishActiveStream(this);
        stream_active = false;
        return 0;
    }
}

int QorePgsqlPreparedStatement::materializeStream(ExceptionSink* xsink) {
    if (checkStreamError(xsink)) {
        return -1;
    }
    while (stream_active) {
        int rc = pullNextStreamChunk(true, xsink);
        if (rc < 0) {
            return -1;
        }
    }
    return 0;
}

int QorePgsqlPreparedStatement::ensureStreamRows(int needed_rows, ExceptionSink* xsink) {
    if (checkStreamError(xsink)) {
        return -1;
    }
    if (!stream_active) {
        return 0;
    }
    if (needed_rows < 0) {
        return materializeStream(xsink);
    }
    // Drop already-consumed rows before pulling more chunks so buffered memory stays bounded
    int cur_rows = res ? PQntuples(res) : 0;
    if (crow >= cur_rows) {
        while (crow >= cur_rows && stream_active) {
            int rc = pullNextStreamChunk(false, xsink);
            if (rc <= 0) {
                crow = 0;
                return rc < 0 ? -1 : 0;
            }
            crow -= cur_rows;
            cur_rows = PQntuples(res);
        }
    } else if (crow > 0 && (cur_rows - crow) < needed_rows) {
        PGresult* compacted = qpg_copy_result_slice(res, crow);
        if (!compacted) {
            conn->abortActiveStream(this);
            stream_active = false;
            stream_error = true;
            stream_error_msg = "out of memory compacting PostgreSQL stream buffer";
            xsink->raiseException("DBI:PGSQL:MEMORY-ERROR", "%s", stream_error_msg.c_str());
            return -1;
        }
        PQclear(res);
        res = compacted;
        stream_dropped_rows = true;
        crow = 0;
        cur_rows = PQntuples(res);
    }
    while (stream_active && (PQntuples(res) - crow) < needed_rows) {
        int rc = pullNextStreamChunk(true, xsink);
        if (rc < 0) {
            return -1;
        }
    }
    return 0;
}

int QorePgsqlPreparedStatement::rowsAffected(ExceptionSink* xsink) {
    if (checkStreamError(xsink)) {
        return -1;
    }
    if (stream_active && materializeStream(xsink)) {
        return -1;
    }
    return QorePgsqlStatement::rowsAffected();
}

QoreHashNode* QorePgsqlPreparedStatement::getOutput(ExceptionSink* xsink) {
    if (checkStreamError(xsink)) {
        return nullptr;
    }
    if (stream_dropped_rows) {
        xsink->raiseException("DBI:PGSQL:STREAM-ERROR",
            "cannot call getOutput() or getOutputRows() after earlier rows of a streaming statement were discarded");
        return nullptr;
    }
    if (stream_active && materializeStream(xsink)) {
        return nullptr;
    }
    return getOutputHash(xsink);
}

QoreHashNode* QorePgsqlPreparedStatement::getOutputRows(ExceptionSink* xsink) {
    return getOutput(xsink);
}

QoreHashNode* QorePgsqlPreparedStatement::fetchRow(ExceptionSink* xsink) {
    if (checkStreamError(xsink)) {
        return nullptr;
    }
    if (crow == -1) {
        xsink->raiseException("DBI:PGSQL-FETCH-ROW-ERROR", "call SQLStatement::next() before calling "
            "SQLStatement::fetchRow()");
        return nullptr;
    }
    return getSingleRowIntern(xsink, crow);
}

QoreListNode* QorePgsqlPreparedStatement::fetchRows(int rows, ExceptionSink *xsink) {
    if (crow == -1)
        crow = 0;
    if (ensureStreamRows(rows, xsink)) {
        return nullptr;
    }
    return getOutputList(xsink, &crow, rows);
}

QoreHashNode* QorePgsqlPreparedStatement::fetchColumns(int rows, ExceptionSink *xsink) {
    if (crow == -1)
        crow = 0;
    if (ensureStreamRows(rows, xsink)) {
        return nullptr;
    }
    return getOutputHash(xsink, false, &crow, rows);
}

#ifdef QDBI_METHOD_STMT_FETCH_COLUMNAR
QoreColumnarResult* QorePgsqlPreparedStatement::fetchColumnar(int rows, ExceptionSink *xsink) {
    if (crow == -1)
        crow = 0;
    if (ensureStreamRows(rows, xsink)) {
        return nullptr;
    }
    return getOutputColumnar(xsink, false, &crow, rows);
}
#endif

QoreHashNode* QorePgsqlStatement::describe(ExceptionSink *xsink) {
    // set up hash for row
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), xsink);
    QoreString namestr("name");
    QoreString maxsizestr("maxsize");
    QoreString typestr("type");
    QoreString dbtypestr("native_type");
    QoreString internalstr("internal_id");

    int columnCount = PQnfields(res);
    for (int i = 0; i < columnCount; ++i) {
        char* columnName = PQfname(res, i);
        Oid columnType = PQftype(res, i);
        int maxsize = PQfsize(res, i);
        int fmod = PQfmod(res, i);

        ReferenceHolder<QoreHashNode> col(new QoreHashNode(autoTypeInfo), xsink);
        col->setKeyValue(namestr, new QoreStringNode(columnName), xsink);
        col->setKeyValue(internalstr, columnType, xsink);

        switch (columnType) {
        case BOOLOID:
            col->setKeyValue(typestr, NT_BOOLEAN, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("boolean"), xsink);
            col->setKeyValue(maxsizestr, maxsize, xsink);
            break;
        case INT8OID:
            col->setKeyValue(typestr, NT_INT, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("bigint"), xsink);
            col->setKeyValue(maxsizestr, maxsize, xsink);
            break;
        case INT2OID:
            col->setKeyValue(typestr, NT_INT, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("smallint"), xsink);
            col->setKeyValue(maxsizestr, maxsize, xsink);
            break;
        case INT4OID:
            col->setKeyValue(typestr, NT_INT, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("integer"), xsink);
            col->setKeyValue(maxsizestr, maxsize, xsink);
            break;
        case OIDOID:
            col->setKeyValue(typestr, NT_INT, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("oid"), xsink);
            col->setKeyValue(maxsizestr, maxsize, xsink);
            break;
        case REGPROCOID:
        case XIDOID:
        case CIDOID:
            col->setKeyValue(typestr, NT_INT, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("n/a"), xsink);
            col->setKeyValue(maxsizestr, maxsize, xsink);
            break;
        case NUMERICOID:
            col->setKeyValue(typestr, NT_NUMBER, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("numeric"), xsink);
            col->setKeyValue(maxsizestr, ((maxsize << 16) | fmod) - /*VARHDRSZ*/4, xsink);
            break;
        case FLOAT4OID:
        case FLOAT8OID:
            col->setKeyValue(typestr, NT_NUMBER, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("float"), xsink);
            col->setKeyValue(maxsizestr, maxsize, xsink);
            break;
        case ABSTIMEOID:
        case RELTIMEOID:
        case DATEOID:
        case TIMEOID:
        case TIMETZOID:
        case TIMESTAMPOID:
        case TIMESTAMPTZOID:
            col->setKeyValue(typestr, NT_DATE, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("todo/fixme"), xsink);
            col->setKeyValue(maxsizestr, maxsize, xsink);
            break;
        case BYTEAOID:
            col->setKeyValue(typestr, NT_BINARY, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("bytea"), xsink);
            col->setKeyValue(maxsizestr, maxsize, xsink);
            break;
        case TEXTOID:
            col->setKeyValue(typestr, NT_STRING, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("text"), xsink);
            col->setKeyValue(maxsizestr, maxsize, xsink);
            break;
        case CHAROID:
            col->setKeyValue(typestr, NT_STRING, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("char"), xsink);
            col->setKeyValue(maxsizestr, fmod - 4, xsink);
            break;
        case VARCHAROID:
            col->setKeyValue(typestr, NT_STRING, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("varchar"), xsink);
            col->setKeyValue(maxsizestr, fmod - 4, xsink);
            break;
        case XMLOID:
            col->setKeyValue(typestr, NT_STRING, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("xml"), xsink);
            col->setKeyValue(maxsizestr, fmod - 4, xsink);
            break;
        case JSONOID:
            col->setKeyValue(typestr, NT_STRING, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("json"), xsink);
            col->setKeyValue(maxsizestr, fmod - 4, xsink);
            break;
        case JSONBOID:
            col->setKeyValue(typestr, NT_STRING, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("jsonb"), xsink);
            col->setKeyValue(maxsizestr, fmod - 4, xsink);
            break;
        default:
            // check for extension types (pgvector, etc.)
            if (conn->getVectorOid() && columnType == conn->getVectorOid()) {
                col->setKeyValue(typestr, NT_LIST, xsink);
                col->setKeyValue(dbtypestr, new QoreStringNode("vector"), xsink);
                col->setKeyValue(maxsizestr, maxsize, xsink);
            } else if (conn->getHalfvecOid() && columnType == conn->getHalfvecOid()) {
                col->setKeyValue(typestr, NT_LIST, xsink);
                col->setKeyValue(dbtypestr, new QoreStringNode("halfvec"), xsink);
                col->setKeyValue(maxsizestr, maxsize, xsink);
            } else if (conn->getSparsevecOid() && columnType == conn->getSparsevecOid()) {
                col->setKeyValue(typestr, NT_HASH, xsink);
                col->setKeyValue(dbtypestr, new QoreStringNode("sparsevec"), xsink);
                col->setKeyValue(maxsizestr, maxsize, xsink);
            } else {
                col->setKeyValue(typestr, -1, xsink);
                col->setKeyValue(dbtypestr, new QoreStringNode("n/a"), xsink);
                col->setKeyValue(maxsizestr, maxsize, xsink);
            }
            break;
        }  // switch

        HashAssignmentHelper hah(**h, columnName);
        if (!hah.get().isNothing()) {
            // find a unique column name
            unsigned num = 1;
            while (true) {
                QoreStringMaker tmp("%s_%d", columnName, num);
                hah.reassign(tmp.c_str());
                if (!hah.get().isNothing()) {
                    ++num;
                    continue;
                }
                break;
            }
        }

        hah.assign(col.release(), xsink);
        if (*xsink)
            return nullptr;
    }

    return h.release();
}

bool QorePgsqlPreparedStatement::next(ExceptionSink* xsink) {
    if (checkStreamError(xsink)) {
        return false;
    }
    assert(res);
    if (crow == INT_MAX) {
        if (stream_active) {
            conn->abortActiveStream(this);
            stream_active = false;
        }
        stream_error = true;
        stream_error_msg = "PostgreSQL streaming statement exceeded maximum row count";
        xsink->raiseException("DBI:PGSQL:STREAM-ERROR", "%s", stream_error_msg.c_str());
        return false;
    }
    ++crow;
    while (crow >= PQntuples(res) && stream_active) {
        int consumed = PQntuples(res);
        int rc = pullNextStreamChunk(false, xsink);
        if (rc <= 0) {
            crow = -1;
            return false;
        }
        crow -= consumed;
    }
    if (crow >= PQntuples(res)) {
        crow = -1;
        return false;
    }
    return true;
}

void QorePgsqlPreparedStatement::reset(ExceptionSink* xsink) {
    if (stream_active) {
        conn->closeActiveStream(this, stream_in_tx);
        stream_active = false;
    }
    stream_error = false;
    stream_dropped_rows = false;
    stream_error_msg.clear();
    stream_received_bytes = 0;
    stream_total_rows = 0;

    if (sql) {
        delete sql;
        sql = nullptr;
    }

    if (do_parse)
        do_parse = false;

    if (targs) {
        targs->deref(xsink);
        targs = nullptr;
    }
    if (bargs) {
        bargs->deref(xsink);
        bargs = nullptr;
    }

    if (crow != -1)
        crow = -1;

    // call parent reset function
    QorePgsqlStatement::reset();
}
