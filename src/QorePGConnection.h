/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
    QorePGConnection.h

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

#ifndef _QORE_QOREPGCONNECTION_H
#define _QORE_QOREPGCONNECTION_H

#include <qore/safe_dslist>
#include <qore/QoreSandboxManager.h>

#include "PgsqlProcessDefaults.h"
#include "PgsqlRedact.h"

#include <atomic>
#include <climits>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <string>

#if defined(QORE_HAS_DBI_PIN_CONNECT_PATH) && defined(__linux__)
//! defined if the UNIX sockets of a connection that a sandbox restricts are reached through their pinned directories
//! (qore#7603)
#define PGSQL_PINNED_SOCKETS 1
#endif

//! the pinned UNIX sockets of a connection, which libpq reaches through private directories (qore#7603)
/** libpq connects to the socket \c .s.PGSQL.<port> in the directory that it is given; each pinned socket is
    therefore given to it as a private directory (created with mkdtemp(), not writable once set up) whose only entry,
    \c .s.PGSQL.<port>, is a link to the procfs path of an \c O_PATH descriptor of the socket file checked, and the
    directory is named by the procfs path of a descriptor of it.  They are kept for the life of the connection, as
    libpq connects again with the same host list (PQreset()).
*/
class PgsqlPinnedSockets {
public:
    DLLLOCAL PgsqlPinnedSockets() = default;
    DLLLOCAL PgsqlPinnedSockets(const PgsqlPinnedSockets&) = delete;
    DLLLOCAL PgsqlPinnedSockets& operator=(const PgsqlPinnedSockets&) = delete;
    DLLLOCAL PgsqlPinnedSockets(PgsqlPinnedSockets&& old) noexcept : entries(std::move(old.entries)) {
        old.entries.clear();
    }

    DLLLOCAL ~PgsqlPinnedSockets();

#ifdef PGSQL_PINNED_SOCKETS
    //! pins the checked socket \a path for libpq's \a port and returns the directory to give libpq in \a host
    /** @return 0 for success, -1 if an exception was raised
    */
    DLLLOCAL int add(Datasource* ds, const char* path, const std::string& port, std::string& host,
            ExceptionSink* xsink);
#endif

private:
    struct Entry;
    std::vector<Entry*> entries;
};

typedef std::vector<std::string> strvec_t;

class QoreColumnarResult;
#ifdef QDBI_METHOD_BULK_LOAD_BEGIN
class QorePGBulkCopyState;
#endif

// necessary in order to avoid conflicts with qore's int64 type
#define HAVE_INT64

// undefine package constants to avoid extraneous warnings
#undef PACKAGE_BUGREPORT
#undef PACKAGE_NAME
#undef PACKAGE_STRING
#undef PACKAGE_TARNAME
#undef PACKAGE_VERSION

#ifdef WIN32
#include <winsock2.h>
#endif

#include <postgres_ext.h>         // for most basic types
#ifdef POSTGRESQL_SERVER_INCLUDES
#include <postgres.h>
#include <utils/nabstime.h>   // for abstime (AbsoluteTime), reltime (RelativeTime), tinterval (TimeInterval)
#include <utils/date.h>       // for date (DateADT)
#include <utils/timestamp.h>  // for interval (Interval*)
#include <storage/itemptr.h>  // for tid (ItemPointer)
#include <utils/date.h>       // for time (TimeADT), time with time zone (TimeTzADT),
#include <utils/timestamp.h>  // for timestamp (Timestamp*)
#include <utils/numeric.h>
#include <utils/inet.h>
#include <utils/geo_decls.h>  // for point, etc
#include <catalog/pg_type.h>
#include <pgtypes_numeric.h>
#else
// the following definitions are taken from PostgreSQL server header files
#define BOOLOID                 16
#define BYTEAOID                17
#define CHAROID                 18
#define NAMEOID                 19
#define INT8OID                 20
#define INT2OID                 21
#define INT2VECTOROID           22
#define INT4OID                 23
#define REGPROCOID              24
#define TEXTOID                 25
#define OIDOID                  26
#define TIDOID                  27
#define XIDOID                  28
#define CIDOID                  29
#define OIDVECTOROID            30
#define JSONOID                 114
#define XMLOID                  142
#define XMLARRAYOID             143
#define JSONARRAYOID            199
#define POINTOID                600
#define LSEGOID                 601
#define PATHOID                 602
#define BOXOID                  603
#define POLYGONOID              604
#define LINEOID                 628
#define FLOAT4OID               700
#define FLOAT8OID               701
#define ABSTIMEOID              702
#define RELTIMEOID              703
#define TINTERVALOID            704
#define UNKNOWNOID              705
#define CIRCLEOID               718
#define CASHOID                 790
#define MACADDROID              829
#define INETOID                 869
#define CIDROID                 650
#define INT4ARRAYOID            1007
#define TEXTARRAYOID            1009
#define FLOAT4ARRAYOID          1021
#define ACLITEMOID              1033
#define CSTRINGARRAYOID         1263
#define BPCHAROID               1042
#define VARCHAROID              1043
#define DATEOID                 1082
#define TIMEOID                 1083
#define TIMESTAMPOID            1114
#define TIMESTAMPTZOID          1184
#define INTERVALOID             1186
#define TIMETZOID               1266
#define BITOID                  1560
#define VARBITOID               1562
#define NUMERICOID              1700
#define REFCURSOROID            1790
#define REGPROCEDUREOID         2202
#define REGOPEROID              2203
#define REGOPERATOROID          2204
#define REGCLASSOID             2205
#define REGTYPEOID              2206
#define REGTYPEARRAYOID         2211
#define TSVECTOROID             3614
#define GTSVECTOROID            3642
#define TSQUERYOID              3615
#define REGCONFIGOID            3734
#define REGDICTIONARYOID        3769
#define RECORDOID               2249
#define RECORDARRAYOID          2287
#define CSTRINGOID              2275
#define ANYOID                  2276
#define ANYARRAYOID             2277
#define VOIDOID                 2278
#define TRIGGEROID              2279
#define LANGUAGE_HANDLEROID     2280
#define INTERNALOID             2281
#define OPAQUEOID               2282
#define ANYELEMENTOID           2283
#define ANYNONARRAYOID          2776
#define ANYENUMOID              3500
#define JSONBOID                3802
#define JSONBARRAYOID           3807
#define UUIDOID                 2950
#define UUIDARRAYOID            2951

typedef struct {
    double x, y;
} Point;

#define MAXDIM 6

//! the largest value that PostgreSQL takes for a field, in bytes (MaxAllocSize on the server: 1 GB - 1)
static constexpr size_t QPG_MAX_FIELD_SIZE = 0x3fffffff;

typedef signed int int32;

typedef int32 AbsoluteTime;
typedef int32 RelativeTime;

typedef struct {
    int32 status;
    AbsoluteTime data[2];
} TimeIntervalData;

typedef TimeIntervalData *TimeInterval;

#define PGSQL_AF_INET   (AF_INET + 0)
#define PGSQL_AF_INET6  (AF_INET + 1)

typedef struct {
    Point p[2];
    double m;
} LSEG;

typedef struct {
    Point high, low;
} BOX;

typedef struct {
    Point center;
    double radius;
} CIRCLE;

typedef unsigned char NumericDigit;
#endif

#include <libpq-fe.h>

#include <map>

// missing defines for array types (from catalog/pg_type.h)
#define QPGT_CIRCLEARRAYOID       719
#define QPGT_MONEYARRAYOID        791
#define QPGT_BOOLARRAYOID         1000
#define QPGT_BYTEAARRAYOID        1001
#define QPGT_NAMEARRAYOID         1003
#define QPGT_INT2ARRAYOID         1005
#define QPGT_INT2VECTORARRAYOID   1006
#ifdef INT4ARRAYOID
#define QPGT_INT4ARRAYOID         INT4ARRAYOID
#else
#define QPGT_INT4ARRAYOID         1007
#endif
#define QPGT_REGPROCARRAYOID      1008
#define QPGT_TEXTARRAYOID         1009
#define QPGT_OIDARRAYOID          1028
#define QPGT_TIDARRAYOID          1010
#define QPGT_XIDARRAYOID          1011
#define QPGT_CIDARRAYOID          1012
#define QPGT_OIDVECTORARRAYOID    1013
#define QPGT_BPCHARARRAYOID       1014
#define QPGT_VARCHARARRAYOID      1015
#define QPGT_INT8ARRAYOID         1016
#define QPGT_POINTARRAYOID        1017
#define QPGT_LSEGARRAYOID         1018
#define QPGT_PATHARRAYOID         1019
#define QPGT_BOXARRAYOID          1020
#define QPGT_FLOAT4ARRAYOID       1021
#define QPGT_FLOAT8ARRAYOID       1022
#define QPGT_ABSTIMEARRAYOID      1023
#define QPGT_RELTIMEARRAYOID      1024
#define QPGT_TINTERVALARRAYOID    1025
#define QPGT_POLYGONARRAYOID      1027
#define QPGT_ACLITEMARRAYOID      1034
#define QPGT_MACADDRARRAYOID      1040
#define QPGT_INETARRAYOID         1041
#define QPGT_CIDRARRAYOID         651
#define QPGT_TIMESTAMPARRAYOID    1115
#define QPGT_DATEARRAYOID         1182
#define QPGT_TIMEARRAYOID         1183
#define QPGT_RECORDARRAYOID       2287
#define QPGT_TIMESTAMPTZARRAYOID  1185
#define QPGT_INTERVALARRAYOID     1187
#define QPGT_NUMERICARRAYOID      1231
#define QPGT_TIMETZARRAYOID       1270
#define QPGT_BITARRAYOID          1561
#define QPGT_VARBITARRAYOID       1563
#define QPGT_REFCURSORARRAYOID    2201
#define QPGT_UUIDARRAYOID         2951
#define QPGT_REGPROCEDUREARRAYOID 2207
#define QPGT_REGOPERARRAYOID      2208
#define QPGT_REGOPERATORARRAYOID  2209
#define QPGT_REGCLASSARRAYOID     2210
#define QPGT_REGTYPEARRAYOID      2211
#define QPGT_ANYARRAYOID          2277

// NOTE: this seems to be the binary format for inet/cidr data from PGSQL
// however I can't find this definition anywhere in the header files!!!
// server/utils/inet.h has a different definition
struct qore_pg_inet_struct {
    unsigned char family;      // PGSQL_AF_INET or PGSQL_AF_INET6
    unsigned char bits;        // number of bits in netmask
    unsigned char type;        // 0 = inet, 1 = cidr */
    unsigned char length;      // length of the following field (NOTE: I added this field)
    unsigned char ipaddr[16];  // up to 128 bits of address
};

struct qore_pg_tuple_id {
    unsigned int block;
    unsigned short index;
};

struct qore_pg_bit {
    unsigned int size;
    unsigned char data[1];
};

struct qore_pg_tinterval {
    int status, t1, t2;
};

struct qore_pg_array_info {
    int dim;
    int lBound;
};

struct qore_pg_array_header {
    int ndim, flags, oid;
    struct qore_pg_array_info info[1];
};

struct qore_pg_numeric_base {
    // number of "digits" in the output - each "digit" is a "short" containing 4 decimal digits
    short ndigits = 0;
    // the exponent of the encoded number
    short weight = 0;
    // the sign of the encoded number
    short sign = 0;
    // the maximum number of decimal digits in the value returned by the server (can be 0 when sending)
    short dscale = 0;

    DLLLOCAL qore_pg_numeric_base() {
    }
};

//! The sign of a positive value in the server's binary \c numeric representation
#define PGSQL_NUMERIC_POS 0x0000
//! The sign of a negative value in the server's binary \c numeric representation
#define PGSQL_NUMERIC_NEG 0x4000
//! The sign of NaN in the server's binary \c numeric representation
#define PGSQL_NUMERIC_NAN 0xC000
//! The sign of positive infinity in the server's binary \c numeric representation (PostgreSQL 14+)
#define PGSQL_NUMERIC_PINF 0xD000
//! The sign of negative infinity in the server's binary \c numeric representation (PostgreSQL 14+)
#define PGSQL_NUMERIC_NINF 0xF000

struct qore_pg_numeric : public qore_pg_numeric_base {
    unsigned short digits[1];

    DLLLOCAL void convertToHost();
    //! Returns an integer if the value is an integer that a 64-bit integer can hold, otherwise a number
    DLLLOCAL QoreValue toOptimal() const;
    DLLLOCAL QoreStringNode* toString() const;
    DLLLOCAL QoreNumberNode* toNumber() const;
    //! Appends the value's text as the server writes it: sign, integer digits, and \c dscale fractional digits
    /** NaN and the infinities are written \c "NaN", \c "Infinity" and \c "-Infinity"
    */
    DLLLOCAL void toStr(QoreString& str) const;

    //! Returns true if the value is an integer that a 64-bit integer can hold
    /** @param str the value's text from toStr()
    */
    DLLLOCAL bool isInt64(const QoreString& str) const;

    // must be called on raw data before convertToHost() is called
    DLLLOCAL size_t rawSize() const;
};

//! The largest display scale the server's binary \c numeric representation can hold
#define PGSQL_MAX_DSCALE 0x3fff
//! The largest base-10000 digit count the server's binary \c numeric representation can hold
#define PGSQL_MAX_NDIGITS 0x7fff

//! Builds the binary \c numeric image sent to the server for a Qore number
/** The number of base-10000 digits needed is a property of the value, not a constant: %Qore
    number arithmetic raises the working precision to keep results exact, so a quotient of
    accumulated sums easily runs to hundreds of decimal digits.  The digit array is therefore
    sized from the value's string representation rather than fixed; getData() returns the
    contiguous header-plus-digits image in network byte order.
*/
struct qore_pg_numeric_out {
    DLLLOCAL qore_pg_numeric_out(const QoreNumberNode* n);

    //! Returns the binary numeric image to send to the server
    DLLLOCAL const char* getData() const {
        return reinterpret_cast<const char*>(buf.data());
    }

    //! Returns the size in bytes of the image returned by getData()
    DLLLOCAL int getSize() const {
        return static_cast<int>(buf.size() * sizeof(unsigned short));
    }

private:
    // number of "digits" in the output - each "digit" is a "short" containing 4 decimal digits
    short ndigits = 0;
    // the exponent of the encoded number
    short weight = 0;
    // the sign of the encoded number
    short sign = 0;
    // the number of decimal digits after the decimal point
    short dscale = 0;
    // the base-10000 digits, most significant first, in host byte order while building
    std::vector<unsigned short> digits;
    // the wire image: ndigits, weight, sign, dscale, then the digits, all in network byte order
    std::vector<unsigned short> buf;

    //! Appends one base-10000 digit; returns false when the wire format cannot hold any more
    DLLLOCAL bool addDigit(unsigned short digit);

    DLLLOCAL void convertToNet();
};

union qore_pg_time {
    int64 i;
    double f;
};

struct qore_pg_interval {
    qore_pg_time time;
    union {
        int month;
        struct {
            int day;
            int month;
        } with_day;
    } rest;
};

struct qore_pg_time_tz_adt {
    qore_pg_time time;
    int zone;
};

class QorePGConnection;
typedef QoreValue (*qore_pg_data_func_t)(char *data, int type, int size, QorePGConnection *conn, const QoreEncoding *enc);

typedef std::map<int, qore_pg_data_func_t> qore_pg_data_map_t;
typedef std::pair<int, qore_pg_data_func_t> qore_pg_array_data_info_t;
typedef std::map<int, qore_pg_array_data_info_t> qore_pg_array_data_map_t;
typedef std::map<int, int> qore_pg_array_type_map_t;

static inline void assign_point(Point &p, Point *raw) {
    p.x = MSBf8(raw->x);
    p.y = MSBf8(raw->y);
};

#define OPT_NUM_OPTIMAL 0  // return numeric as int64 if it fits or "number" if not
#define OPT_NUM_STRING  1  // always return numeric types as strings
#define OPT_NUM_NUMERIC 2  // always return numeric types as "number"

// return optimal numeric values if options are supported
#define OPT_NUM_DEFAULT OPT_NUM_OPTIMAL

// connection (libpq) option names, settable on the datasource
#define PGSQL_OPT_KEEPALIVES          "keepalives"
#define PGSQL_OPT_KEEPALIVES_IDLE     "keepalives-idle"
#define PGSQL_OPT_KEEPALIVES_INTERVAL "keepalives-interval"
#define PGSQL_OPT_KEEPALIVES_COUNT    "keepalives-count"
#define PGSQL_OPT_TX_LOCK_TIMEOUT     "transaction-lock-timeout-ms"
#define PGSQL_OPT_QUERY_TIMEOUT       "query-timeout"
#define PGSQL_OPT_MAX_RESPONSE_SIZE   "max_response_size"
#define PGSQL_OPT_STREAM_ROWS         "stream_rows"
#define PGSQL_OPT_CONNECT_TIMEOUT     "connect-timeout"
#define PGSQL_OPT_TCP_USER_TIMEOUT    "tcp-user-timeout"
#define PGSQL_OPT_APPLICATION_NAME    "application-name"
#define PGSQL_OPT_SSLMODE             "sslmode"
#define PGSQL_OPT_SSLROOTCERT         "sslrootcert"
// the connection takes no value from the process, see PgsqlProcessDefaults.h
#define PGSQL_OPT_NO_PROCESS_DEFAULTS "no-process-defaults"

// connection option defaults: TCP keepalives are enabled with an aggressive idle time so that
// PostgreSQL promptly detects and reaps backends orphaned by an unclean client exit (otherwise idle
// orphans persist until the OS keepalive default, often 2 hours, exhausting max_connections)
#define PGSQL_DEF_KEEPALIVES          true
#define PGSQL_DEF_KEEPALIVES_IDLE     60
#define PGSQL_DEF_KEEPALIVES_INTERVAL 10
#define PGSQL_DEF_KEEPALIVES_COUNT    3
#define PGSQL_DEF_CONNECT_TIMEOUT     0   // 0 = use the libpq default (no client-side connect timeout)
// maximum time in milliseconds that transmitted data may remain unacknowledged before the connection
// is closed (TCP_USER_TIMEOUT); keepalives only probe idle connections, so without this a query in
// flight when the server's host disappears silently blocks until the kernel's retransmission limit
// (about 15 minutes with the Linux default net.ipv4.tcp_retries2 = 15)
#define PGSQL_DEF_TCP_USER_TIMEOUT    30000
// first libpq version supporting the tcp_user_timeout connection parameter (PostgreSQL 12)
#define PGSQL_TCP_USER_TIMEOUT_MIN_LIBPQ 120000
// first libpq version supporting the gssencmode connection parameter (PostgreSQL 12)
#define PGSQL_GSSENCMODE_MIN_LIBPQ 120000

//! RAII helper for PostgreSQL query cancellation
/** Registers a cancel callback with the sandbox manager before blocking operations.
    When requestInterrupt() is called, the callback will use PQcancel() to cancel the query.
*/
class QorePGCancelHelper {
public:
    DLLLOCAL QorePGCancelHelper(PGconn* conn);
    DLLLOCAL ~QorePGCancelHelper();

    // Non-copyable
    QorePGCancelHelper(const QorePGCancelHelper&) = delete;
    QorePGCancelHelper& operator=(const QorePGCancelHelper&) = delete;

private:
    PGconn* conn;
    //! the governing sandbox, whose interrupt cancels the running query; not a policy check, so a
    //! system-policy capability (a policy barrier) does not stop the sandbox from interrupting it
    QoreSandboxManagerHelper smh{QoreSandboxManagerHelper::All};
    // Use atomic pointer for thread safety with callback invocation
    std::atomic<PGcancel*> cancel_obj;
};

//! A time zone given with the "timezone" option, in the forms understood by both Qore and PostgreSQL
class QorePGTimeZoneSpec {
public:
    //! the zone used to convert date/time values on the client; nullptr = UTC
    const AbstractQoreZoneInfo* zone = nullptr;
    //! true for a UTC offset, false for a region name
    bool is_offset = false;
    //! the UTC offset in minutes east of UTC (UTC offsets only)
    int offset_minutes = 0;
    //! the region name as given (region names only)
    std::string region;
    //! the option value as given, for messages
    std::string name;

    //! Parses and validates a "timezone" option value
    /** @return 0 for success, -1 for error (exception raised)
    */
    DLLLOCAL int parse(const char* value, ExceptionSink* xsink);

    //! Returns the SET TIME ZONE statement for this zone on the given connection
    /** @return 0 for success, -1 for error (exception raised)
    */
    /** @param conn the connection, which masks its values in a libpq message
    */
    DLLLOCAL int getSql(const QorePGConnection& conn, PGconn* pc, std::string& sql, ExceptionSink* xsink) const;

    //! Sets the specification from a client zone (the zone of the Program that opens the connection)
    /** A zone loaded from a file (ex: \c TZ=":/etc/localtime") is named by its path below the zoneinfo directory

        @return 0 for success, -1 if the zone has no region name that can be set on the server (no exception)
    */
    DLLLOCAL int setFromZone(const AbstractQoreZoneInfo* tz);

    //! Returns true if both specifications set the same session zone
    DLLLOCAL bool sameAs(const QorePGTimeZoneSpec& other) const {
        return is_offset == other.is_offset && offset_minutes == other.offset_minutes && region == other.region;
    }

private:
    DLLLOCAL int parseOffset(const char* value, ExceptionSink* xsink);
    DLLLOCAL int parseRegion(const char* value, ExceptionSink* xsink);
};

class QorePgsqlPreparedStatement;

class QorePGConnection {
protected:
    Datasource* ds;
    //! the pinned UNIX socket directories that the connection string names; declared before pc and released after
    //! the connection is closed (in the destructor)
    PgsqlPinnedSockets pinned;
    PGconn* pc;
    const AbstractQoreZoneInfo* server_tz;
    //! the connection's values (user name, password, database, host) that are masked in messages; see redact()
    /** the driver's own messages do not name them (qore#6992)
    */
    qore_pgsql_redact::secret_list_t secrets;
    bool interval_has_day, integer_datetimes;
    int numeric_support;

    // libpq connection options (applied to the conninfo at connect time)
    bool opt_keepalives = PGSQL_DEF_KEEPALIVES;
    bool opt_no_process_defaults = false;
    int opt_keepalives_idle = PGSQL_DEF_KEEPALIVES_IDLE;
    int opt_keepalives_interval = PGSQL_DEF_KEEPALIVES_INTERVAL;
    int opt_keepalives_count = PGSQL_DEF_KEEPALIVES_COUNT;
    int opt_query_timeout = 0;
    int64 opt_max_response_size = 0;
    int opt_stream_rows = 0;
    //! Currently streaming SQLStatement on this connection, if any (qore#10298)
    QorePgsqlPreparedStatement* active_stream = nullptr;
    int opt_tx_lock_timeout = 0;
    // true while the waits for the server are limited without the option; see QpgWaitLimit
    bool limit_wait = false;
    int opt_connect_timeout = PGSQL_DEF_CONNECT_TIMEOUT;
    int opt_tcp_user_timeout = PGSQL_DEF_TCP_USER_TIMEOUT;
    // true if tcp-user-timeout was set explicitly in the datasource options; an explicit value is
    // always passed to libpq, while the default is omitted when the client library cannot accept it
    bool opt_tcp_user_timeout_set = false;
    // libpq application_name reported to the server (visible in pg_stat_activity.application_name);
    // empty means unset (libpq default applies)
    std::string opt_application_name;
    // libpq sslmode ("disable", "allow", "prefer", "require", "verify-ca", "verify-full");
    // empty means unset (libpq default / PGSSLMODE applies)
    std::string opt_sslmode;
    // libpq sslrootcert (path to trusted CA certificate file); empty means unset
    std::string opt_sslrootcert;

    // true if the session's zone is set to session_tz on every connection: the "timezone" option, or without it the
    // zone of the Program that opened the connection, when that zone has a region name that the server knows
    bool session_tz_set = false;
    // true if session_tz is the Program's zone (no "timezone" option): a server that does not know it keeps its own
    bool session_tz_implicit = false;
    // the zone set on the session when session_tz_set is true
    QorePGTimeZoneSpec session_tz;
    // the TimeZone parameter value reported by the server after the zone was set
    std::string session_tz_reported;
    // true if the zone was set in a transaction that has not ended yet; PostgreSQL reverts it on rollback
    bool session_tz_in_trans = false;
    //! a transaction was lost with its session and the loss has not been ended by commit() or rollback() yet
    bool tx_lost = false;
    //! the server can have committed a statement on its own in the datasource's transaction, see partlyCommitted()
    bool tx_partly_committed = false;
    //! the last command was given to libpq while the connection was up, so the server can have received it
    bool command_sent = false;
    //! Last ReadyForQuery of this session. libpq forgets it on connection loss.
    PGTransactionStatusType last_status = PQTRANS_UNKNOWN;

    // Dynamic extension type OIDs (discovered per-connection from pg_type)
    // 0 means the type is not available (extension not installed)
    Oid vector_oid = 0;
    Oid vector_array_oid = 0;
    Oid halfvec_oid = 0;
    Oid halfvec_array_oid = 0;
    Oid sparsevec_oid = 0;
    Oid sparsevec_array_oid = 0;

    // the number of fractional digits of money values in the session (lc_monetary), as last read by
    // readMoneyFracDigits()
    int money_frac_digits = 2;

#ifdef QDBI_METHOD_BULK_LOAD_BEGIN
    //! active driver-native COPY FROM STDIN protocol state
    QorePGBulkCopyState* bulk_copy = nullptr;
#endif

    //! true if a reconnect was refused or transaction setup cleanup failed: the driver call aborts the
    //! connection when it ends (QorePGAbortGuard), so that the next use reopens it with Datasource::open()
    bool abort_pending = false;

public:
    DLLLOCAL QorePGConnection(Datasource* d, const char *str, bool host_values, ExceptionSink *xsink,
        PgsqlPinnedSockets&& pinned = PgsqlPinnedSockets());
    DLLLOCAL ~QorePGConnection();

    DLLLOCAL int commit(ExceptionSink *xsink);
    DLLLOCAL int rollback( ExceptionSink *xsink);
    DLLLOCAL QoreListNode* selectRows(const QoreString *qstr, const QoreListNode *args, ExceptionSink *xsink);
#ifdef QDBI_METHOD_SELECT_TYPED
    DLLLOCAL QoreValue selectRowsTyped(const QoreString *qstr, const QoreListNode *args, ExceptionSink *xsink);
#endif
    DLLLOCAL QoreHashNode* selectRow(const QoreString *qstr, const QoreListNode *args, ExceptionSink *xsink);
    DLLLOCAL QoreValue select(const QoreString *qstr, const QoreListNode *args, ExceptionSink *xsink);
#ifdef QDBI_METHOD_SELECT_TYPED
    DLLLOCAL QoreValue selectTyped(const QoreString *qstr, const QoreListNode *args, ExceptionSink *xsink);
#endif
#ifdef QDBI_METHOD_SELECT_COLUMNAR
    DLLLOCAL QoreColumnarResult* selectColumnar(const QoreString *qstr, const QoreListNode *args,
        ExceptionSink *xsink);
#endif
    DLLLOCAL QoreValue exec(const QoreString *qstr, const QoreListNode *args, ExceptionSink *xsink);
    DLLLOCAL QoreValue execRaw(const QoreString *qstr, ExceptionSink *xsink);
    DLLLOCAL int begin_transaction(ExceptionSink *xsink);

    //! Returns true if the SQL is a COPY ... FROM STDIN command
    DLLLOCAL static bool isCopyFromStdin(const QoreString* qstr);

    //! Executes a COPY ... FROM STDIN command using the COPY protocol
    DLLLOCAL QoreValue copyFromStdin(const QoreString* qstr, const QoreListNode* args, ExceptionSink* xsink);
#ifdef QDBI_METHOD_BULK_LOAD_BEGIN
    //! Starts a driver-native COPY FROM STDIN operation
    DLLLOCAL int bulkLoadBegin(const QoreString* table, const QoreListNode* columns,
        const QoreHashNode* options, ExceptionSink* xsink);

    //! Sends one hash-of-columns block to the active native COPY operation
    DLLLOCAL int bulkLoadRows(const QoreHashNode* rows, ExceptionSink* xsink);

    //! Finishes or aborts the active native COPY operation
    DLLLOCAL int bulkLoadEnd(bool success, ExceptionSink* xsink);
#endif
    DLLLOCAL bool has_interval_day() const { return interval_has_day; }
    DLLLOCAL bool has_integer_datetimes() const { return integer_datetimes; }
    DLLLOCAL int get_server_version() const;

    //! Discovers pgvector extension type OIDs from pg_type catalog
    /** Called at connection time; silently does nothing if pgvector is not installed.
    */
    DLLLOCAL void discoverExtensionTypes(ExceptionSink* xsink);

    //! Resolves an extension type name to its per-connection OID
    /** @return the OID, or 0 if the type is not available on this connection
    */
    DLLLOCAL Oid resolveExtensionTypeName(const char* type_name) const;

    //! Returns the array OID for a given extension scalar OID
    /** @return the array OID, or 0 if not found
    */
    DLLLOCAL Oid getExtensionArrayOid(Oid scalar_oid) const;

    //! Looks up a dynamic data conversion function for the given OID
    /** @return the conversion function, or nullptr if the OID is not a known extension type
    */
    DLLLOCAL qore_pg_data_func_t getExtensionDataFunc(Oid oid) const;

    //! Looks up a dynamic array data conversion entry for the given OID
    /** @param[out] element_oid set to the element OID if found
        @param[out] func set to the element conversion function if found
        @return true if the OID is a known extension array type
    */
    DLLLOCAL bool getExtensionArrayDataFunc(Oid oid, int& element_oid,
        qore_pg_data_func_t& func) const;

    DLLLOCAL Oid getVectorOid() const { return vector_oid; }
    DLLLOCAL Oid getVectorArrayOid() const { return vector_array_oid; }
    DLLLOCAL Oid getHalfvecOid() const { return halfvec_oid; }
    DLLLOCAL Oid getHalfvecArrayOid() const { return halfvec_array_oid; }
    DLLLOCAL Oid getSparsevecOid() const { return sparsevec_oid; }
    DLLLOCAL Oid getSparsevecArrayOid() const { return sparsevec_array_oid; }

    //! Returns true if the vector type is available on this connection
    DLLLOCAL bool hasVectorType() const { return vector_oid != 0; }

    //! masks the connection's user name, password, database and host in a message of libpq or of the server
    /** see PgsqlRedact.h for how the values are matched
    */
    DLLLOCAL void redact(std::string& text) const {
        qore_pgsql_redact::redact(text, secrets);
    }

    //! returns a message of libpq or of the server with the connection's values masked; \a msg may be null
    DLLLOCAL std::string redacted(const char* msg) const {
        std::string text = msg ? msg : "";
        redact(text);
        return text;
    }

    //! returns the error message of the result, or of the connection if there is no result, with the connection's
    //! values masked
    DLLLOCAL std::string getRedactedErrorMessage(const PGresult* res) const {
        return redacted(getErrorMessage(res));
    }

    //! validates a tcp-user-timeout option value and stores it in \a out
    /** @return 0 for success, -1 if the value is out of range (exception raised)
    */
    DLLLOCAL static int parseTcpUserTimeoutOption(const QoreValue val, int& out, ExceptionSink* xsink) {
        int64 v = val.getAsBigInt();
        if (v < 0 || v > INT_MAX) {
            xsink->raiseException("DBI:PGSQL-OPTION-ERROR", "invalid '%s' value " QLLD "; expecting a "
                "number of milliseconds from 0 to %d (0 = use the operating system default)",
                PGSQL_OPT_TCP_USER_TIMEOUT, v, INT_MAX);
            return -1;
        }
        out = static_cast<int>(v);
        return 0;
    }

    //! validates an sslmode option value and stores it in \a out (NOTHING clears \a out)
    /** @return 0 for success, -1 if the value is unknown (exception raised)
    */
    DLLLOCAL static int parseSslModeOption(const QoreValue val, std::string& out, ExceptionSink* xsink) {
        if (val.isNothing()) {
            out.clear();
            return 0;
        }
        QoreStringValueHelper str(val);
        const char* s = str->c_str();
        if (!strcmp(s, "disable") || !strcmp(s, "allow") || !strcmp(s, "prefer")
                || !strcmp(s, "require") || !strcmp(s, "verify-ca") || !strcmp(s, "verify-full")) {
            out = s;
            return 0;
        }
        xsink->raiseException("DBI:PGSQL-OPTION-ERROR", "invalid '%s' value; valid values are: "
            "'disable', 'allow', 'prefer', 'require', 'verify-ca', 'verify-full'", PGSQL_OPT_SSLMODE);
        return -1;
    }

    //! validates an sslrootcert option value (including filesystem restrictions of its setter and readability;
    //! NOTHING clears \a out)
    /** @return 0 for success, -1 if invalid, unreadable, or denied by filesystem restrictions (exception raised)
    */
    DLLLOCAL static int parseSslRootCertOption(const Datasource* ds, const QoreValue val, std::string& out,
            ExceptionSink* xsink) {
        if (val.isNothing()) {
            out.clear();
            return 0;
        }
        QoreStringValueHelper str(val);
        if (str->empty()) {
            xsink->raiseException("DBI:PGSQL-OPTION-ERROR", "invalid '%s' value: path must not be empty",
                PGSQL_OPT_SSLROOTCERT);
            return -1;
        }
#ifdef HAVE_PQLIBVERSION
        // libpq 16+ special keyword "system" uses the OS trust store rather than a file path on disk;
        // before libpq 16 "system" is treated as a plain file name and must go through the checks below
        if (!strcmp(str->c_str(), "system") && PQlibVersion() >= 160000) {
            out = "system";
            return 0;
        }
#endif
#ifdef _QORE_HAS_DATASOURCE_OPTION_RESTRICTIONS
        QoreModuleCommandRestrictions restrictions;
        if (ds && ds->getOptionRestrictions(PGSQL_OPT_SSLROOTCERT, restrictions)) {
            if (restrictions.hasAny(PO_NO_FILESYSTEM)) {
                xsink->raiseException("FILESYSTEM-ACCESS-DENIED", "option '%s' cannot be set by code with "
                    "PO_NO_FILESYSTEM", PGSQL_OPT_SSLROOTCERT);
                return -1;
            }
            ReferenceHolder<QoreSandboxManager> sm(ds->getOptionPolicyManagerRef(PGSQL_OPT_SSLROOTCERT), xsink);
            if (sm && !sm->checkFilesystemAccess(str->c_str(), QSEC_READ, xsink)) {
                return -1;
            }
        } else {
            if (QoreModuleCommandRestrictions::getCallerRestrictions().hasAny(PO_NO_FILESYSTEM)) {
                xsink->raiseException("FILESYSTEM-ACCESS-DENIED", "option '%s' cannot be set by code with "
                    "PO_NO_FILESYSTEM", PGSQL_OPT_SSLROOTCERT);
                return -1;
            }
            QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
            if (smh && !smh->checkFilesystemAccess(str->c_str(), QSEC_READ, xsink)) {
                return -1;
            }
        }
#endif
        struct stat st;
        if (stat(str->c_str(), &st) != 0 || S_ISDIR(st.st_mode) || access(str->c_str(), R_OK) != 0) {
            xsink->raiseException("DBI:PGSQL-OPTION-ERROR", "option '%s' file cannot be read",
                PGSQL_OPT_SSLROOTCERT);
            return -1;
        }
        out = str->c_str();
        return 0;
    }

    //! returns true if the given sslmode requires TLS encryption on TCP connections
    DLLLOCAL static bool sslModeRequiresTls(const std::string& mode) {
        return mode == "require" || mode == "verify-ca" || mode == "verify-full";
    }

    DLLLOCAL int setOption(const char* opt, const QoreValue val, ExceptionSink* xsink) {
        if (!strcasecmp(opt, DBI_OPT_NUMBER_OPT)) {
            numeric_support = OPT_NUM_OPTIMAL;
            return 0;
        }
        if (!strcasecmp(opt, DBI_OPT_NUMBER_STRING)) {
            numeric_support = OPT_NUM_STRING;
            return 0;
        }
        if (!strcasecmp(opt, DBI_OPT_NUMBER_NUMERIC)) {
            numeric_support = OPT_NUM_NUMERIC;
            return 0;
        }
        // connection options: stored for introspection; they are applied to the libpq conninfo at
        // connect time, so a change made on an open datasource takes effect on the next connection
        if (!strcasecmp(opt, PGSQL_OPT_KEEPALIVES)) {
            opt_keepalives = val.getAsBool();
            return 0;
        }
        if (!strcasecmp(opt, PGSQL_OPT_KEEPALIVES_IDLE)) {
            opt_keepalives_idle = static_cast<int>(val.getAsBigInt());
            return 0;
        }
        if (!strcasecmp(opt, PGSQL_OPT_KEEPALIVES_INTERVAL)) {
            opt_keepalives_interval = static_cast<int>(val.getAsBigInt());
            return 0;
        }
        if (!strcasecmp(opt, PGSQL_OPT_KEEPALIVES_COUNT)) {
            opt_keepalives_count = static_cast<int>(val.getAsBigInt());
            return 0;
        }
        if (!strcasecmp(opt, PGSQL_OPT_TX_LOCK_TIMEOUT)) {
            int64 timeout = val.getAsBigInt();
            if (timeout < 0 || timeout > INT_MAX) {
                xsink->raiseException("DBI:PGSQL-OPTION-ERROR", PGSQL_OPT_TX_LOCK_TIMEOUT
                    " must be 0 through %d milliseconds", INT_MAX);
                return -1;
            }
            opt_tx_lock_timeout = static_cast<int>(timeout);
            return 0;
        }
        if (!strcasecmp(opt, PGSQL_OPT_QUERY_TIMEOUT)) {
            int64 timeout = val.getAsBigInt();
            if (timeout < 0 || timeout > INT_MAX) {
                xsink->raiseException("DBI:PGSQL-OPTION-ERROR", "query-timeout must be 0 through %d milliseconds",
                    INT_MAX);
                return -1;
            }
            opt_query_timeout = static_cast<int>(timeout);
            return 0;
        }
        if (!strcasecmp(opt, PGSQL_OPT_MAX_RESPONSE_SIZE)) {
            int64 limit = val.getAsBigInt();
            if (limit < 0) {
                xsink->raiseException("DBI:PGSQL-OPTION-ERROR", "max_response_size must be >= 0 (got %lld)",
                    static_cast<long long>(limit));
                return -1;
            }
            opt_max_response_size = limit;
            return 0;
        }
        if (!strcasecmp(opt, PGSQL_OPT_STREAM_ROWS)) {
            int64 rows = val.getAsBigInt();
            if (rows < 0 || rows > INT_MAX) {
                xsink->raiseException("DBI:PGSQL-OPTION-ERROR", "stream_rows must be 0 through %d (got %lld)",
                    INT_MAX, static_cast<long long>(rows));
                return -1;
            }
            opt_stream_rows = static_cast<int>(rows);
            return 0;
        }
        if (!strcasecmp(opt, PGSQL_OPT_CONNECT_TIMEOUT)) {
            opt_connect_timeout = static_cast<int>(val.getAsBigInt());
            return 0;
        }
        if (!strcasecmp(opt, PGSQL_OPT_TCP_USER_TIMEOUT)) {
            return parseTcpUserTimeoutOption(val, opt_tcp_user_timeout, xsink);
        }
        if (!strcasecmp(opt, PGSQL_OPT_NO_PROCESS_DEFAULTS)) {
            return qore_pgsql_defaults::parse_no_process_defaults(val, opt_no_process_defaults, xsink);
        }
        if (!strcasecmp(opt, PGSQL_OPT_APPLICATION_NAME)) {
            QoreStringValueHelper str(val);
            opt_application_name = str->c_str();
            return 0;
        }
        if (!strcasecmp(opt, PGSQL_OPT_SSLMODE)) {
            return parseSslModeOption(val, opt_sslmode, xsink);
        }
        if (!strcasecmp(opt, PGSQL_OPT_SSLROOTCERT)) {
            return parseSslRootCertOption(ds, val, opt_sslrootcert, xsink);
        }
        assert(!strcasecmp(opt, DBI_OPT_TIMEZONE));
        assert(val.getType() == NT_STRING);
        QoreStringValueHelper str(val);
        return setTimeZoneOption(str->c_str(), xsink);
    }

    //! Sets the declared time zone and the session's zone to the given "timezone" option value
    /** The declared zone is left unchanged if the value is invalid or cannot be set on the session

        @return 0 for success, -1 for error (exception raised)
    */
    DLLLOCAL int setTimeZoneOption(const char* value, ExceptionSink* xsink);

    //! Restores the session settings made after connecting once the connection was reestablished with PQreset()
    /** libpq reconnects with the connection string's parameters only, so the client encoding and the declared
        time zone, which are set after connecting, have to be set again

        @return 0 for success, -1 for error (exception raised)
    */
    DLLLOCAL int restoreSession(ExceptionSink* xsink);

    //! Sets the declared zone again if a transaction that set it ended and the server reverted it
    /** @return 0 for success (or if nothing had to be done), -1 for error (exception raised)
    */
    DLLLOCAL int checkSessionTimeZone(ExceptionSink* xsink) {
        if (!session_tz_in_trans || PQtransactionStatus(pc) != PQTRANS_IDLE) {
            return 0;
        }
        session_tz_in_trans = false;
        const char* current = PQparameterStatus(pc, "TimeZone");
        if (current && session_tz_reported == current) {
            return 0;
        }
        return applySessionTimeZone(session_tz, xsink);
    }

    //! Reads the number of fractional digits of money values in the session from the server
    /** A money value is an integer in the smallest unit of the currency of the session's \c lc_monetary setting,
        which can change at any time; the number of fractional digits is read for every statement that binds or
        returns money values

        @return 0 for success, -1 for error (exception raised)
    */
    DLLLOCAL int readMoneyFracDigits(ExceptionSink* xsink);

    //! Returns the number of fractional digits of money values in the session, as last read
    DLLLOCAL int getMoneyFracDigits() const {
        return money_frac_digits;
    }

    DLLLOCAL QoreValue getOption(const char* opt) {
        if (!strcasecmp(opt, DBI_OPT_NUMBER_OPT))
            return numeric_support == OPT_NUM_OPTIMAL;

        if (!strcasecmp(opt, DBI_OPT_NUMBER_STRING))
            return numeric_support == OPT_NUM_STRING;

        if (!strcasecmp(opt, DBI_OPT_NUMBER_NUMERIC))
            return numeric_support == OPT_NUM_NUMERIC;

        if (!strcasecmp(opt, PGSQL_OPT_KEEPALIVES))
            return opt_keepalives;
        if (!strcasecmp(opt, PGSQL_OPT_KEEPALIVES_IDLE))
            return static_cast<int64>(opt_keepalives_idle);
        if (!strcasecmp(opt, PGSQL_OPT_KEEPALIVES_INTERVAL))
            return static_cast<int64>(opt_keepalives_interval);
        if (!strcasecmp(opt, PGSQL_OPT_KEEPALIVES_COUNT))
            return static_cast<int64>(opt_keepalives_count);
        if (!strcasecmp(opt, PGSQL_OPT_CONNECT_TIMEOUT))
            return static_cast<int64>(opt_connect_timeout);
        if (!strcasecmp(opt, PGSQL_OPT_TX_LOCK_TIMEOUT))
            return static_cast<int64>(opt_tx_lock_timeout);
        if (!strcasecmp(opt, PGSQL_OPT_QUERY_TIMEOUT))
            return static_cast<int64>(opt_query_timeout);
        if (!strcasecmp(opt, PGSQL_OPT_MAX_RESPONSE_SIZE))
            return opt_max_response_size;
        if (!strcasecmp(opt, PGSQL_OPT_STREAM_ROWS))
            return static_cast<int64>(opt_stream_rows);
        if (!strcasecmp(opt, PGSQL_OPT_TCP_USER_TIMEOUT))
            return static_cast<int64>(opt_tcp_user_timeout);
        if (!strcasecmp(opt, PGSQL_OPT_NO_PROCESS_DEFAULTS))
            return opt_no_process_defaults;
        if (!strcasecmp(opt, PGSQL_OPT_APPLICATION_NAME))
            return new QoreStringNode(opt_application_name.c_str());
        if (!strcasecmp(opt, PGSQL_OPT_SSLMODE)) {
            if (!opt_sslmode.empty()) {
                return new QoreStringNode(opt_sslmode);
            }
            return QoreValue();
        }
        if (!strcasecmp(opt, PGSQL_OPT_SSLROOTCERT)) {
            if (!opt_sslrootcert.empty()) {
                return new QoreStringNode(opt_sslrootcert);
            }
            return QoreValue();
        }

        assert(!strcasecmp(opt, DBI_OPT_TIMEZONE));
        // the option reports only a value it accepts, so a copy of the connection's configuration (ex:
        // Datasource::getConfigHash()) opens: the zone set on the session, or none when the Program's zone has no
        // name the server knows, such as a zone loaded from a file outside of any zoneinfo directory (whose name
        // is its path); the copy then uses the same Program zone
        if (session_tz_set && !session_tz.name.empty()) {
            return new QoreStringNode(session_tz.name);
        }
        return QoreValue();
    }

    DLLLOCAL int getNumeric() const { return numeric_support; }

    DLLLOCAL const AbstractQoreZoneInfo* getTZ() const {
        return server_tz;
    }

    DLLLOCAL int checkResult(PGresult* res, ExceptionSink* xsink) {
        ExecStatusType rc = PQresultStatus(res);
        if (rc != PGRES_COMMAND_OK && rc != PGRES_TUPLES_OK) {
            //printd(5, "PQresultStatus() returned %d\n", rc);
            return doError(res, xsink);
        }
        return 0;
    }

    DLLLOCAL int checkClearResult(bool lost_connection, PGresult*& res, ExceptionSink* xsink) {
        if (lost_connection) {
            // lost connection error is raised if a transaction was in progress before this call
            if (!res) {
                // issue #4368 if no transaction was in progress, raise a lost connection error here
                if (!xsink->isException()) {
                    doLostConnectionError(false, res, xsink);
                }
                return -1;
            }
        }
        int rc = checkResult(res, xsink);
        if (rc) {
            PQclear(res);
            res = nullptr;
        }
        return rc;
    }

    // Draining an asynchronous query can clear the connection message while the result retains its diagnostics.
    DLLLOCAL const char* getErrorMessage(const PGresult* res) const {
        return res ? PQresultErrorMessage(res) : PQerrorMessage(pc);
    }

    DLLLOCAL std::string getLoginMessage(std::string& state) const;

    DLLLOCAL int doError(PGresult *res, ExceptionSink *xsink, bool login = false) {
        // libpq and server messages can name the connection's values (ex: the role or the database of a failed
        // connection), which are masked; the rest of the message is kept
        std::string state;
        std::string err = login ? getLoginMessage(state) : getRedactedErrorMessage(res);
        size_t start = (!err.compare(0, 8, "ERROR:  ") || !err.compare(0, 8, "FATAL:  ")) ? 8 : 0;
        QoreStringNode* desc = new QoreStringNode(err.c_str() + start);
        desc->chomp();

        QoreHashNode* arg = getExceptionArg(res, xsink);
        if (!state.empty()) {
            arg->setKeyValue("alterr", new QoreStringNode(state.c_str()), xsink);
        }

        xsink->raiseExceptionArg("DBI:PGSQL:ERROR", arg, desc);
        checkStandbyReadOnly(res, xsink);
        return -1;
    }

    //! Reconnects a connection that a write was refused on because its server is a hot standby
    /** A primary that is demoted in a failover keeps serving its sessions, and a session that reconnected while the
        old primary was still the target of its address reaches it again as a standby: every write then fails with
        SQLSTATE @c 25006 (read_only_sql_transaction) on a connection that is otherwise healthy, so a retry on the
        same connection fails the same way for as long as the session lives.  When the server reports
        @c in_hot_standby, the connection is reset at once: the next statement runs on a new connection made
        through the connection's address, which reaches the current primary.  In a transaction, the transaction is
        lost with the session, and @c DBI:PGSQL:CONNECTION-ERROR is raised as when the connection is lost in a
        transaction.  A read-only transaction a session asked for on a primary keeps its connection.

        @return 0 if nothing had to be done or the connection was reset, -1 for error (exception raised)
    */
    DLLLOCAL int checkStandbyReadOnly(const PGresult* res, ExceptionSink* xsink);

    enum class Request { Execute, Prepare, Describe };

    DLLLOCAL int64 getMaxResponseSize() const {
        return opt_max_response_size;
    }

    DLLLOCAL int getStreamRows() const {
        return opt_stream_rows;
    }

    DLLLOCAL QorePgsqlPreparedStatement* getActiveStream() const {
        return active_stream;
    }

    DLLLOCAL void setActiveStream(QorePgsqlPreparedStatement* stmt) {
        active_stream = stmt;
    }

    DLLLOCAL void finishActiveStream(QorePgsqlPreparedStatement* stmt) {
        if (active_stream == stmt) {
            active_stream = nullptr;
            rememberStatus();
        }
    }

    //! Pulls the next PGresult* for an active streaming statement, handling non-blocking poll, timeout, and cancel
    DLLLOCAL PGresult* getNextStreamResult(ExceptionSink* xsink);

    //! Drains any remaining PGresult* until nullptr using non-blocking poll/timeout/cancel; returns first fatal error
    //! result (caller owns it) if any
    DLLLOCAL PGresult* drainStreamRemaining(ExceptionSink* xsink);

    //! Materializes all remaining chunks of active_stream into a single PGresult (under max_response_size)
    DLLLOCAL int materializeActiveStream(ExceptionSink* xsink);

    //! Closes an active stream when its statement is reset/closed: drains without cancelling in an open transaction,
    //! cancels and drains outside a transaction
    DLLLOCAL void closeActiveStream(QorePgsqlPreparedStatement* stmt, bool in_tx);

    //! Cancels and drains the active stream (used on error, limit violation, thread cancel, or rollback)
    DLLLOCAL void abortActiveStream(QorePgsqlPreparedStatement* stmt);

    //! Executes a synchronous query. A negative parameter count selects the simple-query protocol.
    /** Every send of the driver goes through here (statements, native COPY, bulk load, session settings): when the
        connection is found lost by a send and a transaction was open before it (the server's own report of the last
        statement, or the datasource's flags), the transaction is recorded as lost (see transactionLost()), so that no
        later statement runs in autocommit mode on the connection that is reset afterwards (qore#9602)
    */
    DLLLOCAL PGresult* execQuery(const char* sql, int nparams, const Oid* types, const char* const* values,
        const int* lengths, const int* formats, int result_format, ExceptionSink* xsink,
        Request request = Request::Execute, bool enforce_size_limit = false, int* out_cmd_tuples = nullptr,
        QorePgsqlPreparedStatement* stream_stmt = nullptr);

    //! the send itself of execQuery(), which records nothing
    DLLLOCAL PGresult* execQueryImpl(const char* sql, int nparams, const Oid* types, const char* const* values,
        const int* lengths, const int* formats, int result_format, ExceptionSink* xsink, Request request,
        bool enforce_size_limit = false, int* out_cmd_tuples = nullptr,
        QorePgsqlPreparedStatement* stream_stmt = nullptr);

    //! raises DBI:PGSQL:CONNECTION-ERROR and returns true if the result of a send that does not reset the connection
    //! (native COPY, session settings) shows that the connection was lost with a transaction open (qore#9602)
    /** @param res the result of the send, if any; it is not released here */
    DLLLOCAL bool raiseIfLostInTransaction(const PGresult* res, ExceptionSink* xsink) const {
        if (!tx_lost || !pc || PQstatus(pc) != CONNECTION_BAD) {
            return false;
        }
        doLostConnectionError(true, res, xsink);
        return true;
    }

    DLLLOCAL PGresult* execCommand(const char* sql, ExceptionSink* xsink) {
        return execQuery(sql, -1, nullptr, nullptr, nullptr, nullptr, 0, xsink);
    }

    DLLLOCAL PGconn* get() const {
        return pc;
    }

    DLLLOCAL Datasource* getDs() const {
        return ds;
    }

    //! Remember each completed command, including a failed one. COPY is still active until its final answer.
    DLLLOCAL void rememberStatus() {
        if (pc) {
            PGTransactionStatusType status = PQtransactionStatus(pc);
            if (status != PQTRANS_UNKNOWN && status != PQTRANS_ACTIVE) {
                last_status = status;
            }
        }
    }

    //! In autocommit mode only the server knows whether SQL opened a transaction. Older Qore versions
    /** also set the datasource flags for an SQLStatement that just held the connection (qore#9797).
        Otherwise keep both flags: beginTransaction() counts even before the first statement (qore#9575).
    */
    DLLLOCAL bool wasInTransaction(bool server_tx) const {
        return server_tx || (!autoCommit() && datasourceInTransaction());
    }

    //! A COMMIT in a failed transaction can only roll it back. Read before sending the command.
    DLLLOCAL bool serverTransactionFailed() const {
        return last_status == PQTRANS_INERROR;
    }

    //! returns true if the server had a transaction open (also a failed one) when the last statement ended
    DLLLOCAL bool serverInTransaction() const {
        return last_status == PQTRANS_INTRANS || last_status == PQTRANS_INERROR;
    }

    //! returns true if a transaction that the caller started was lost with its session and the loss has been reported
    /** until the caller ends the transaction with commit() or rollback(), every statement and commit() raises
        DBI:PGSQL:CONNECTION-ERROR: the new session must never run work of the lost transaction in autocommit mode
        (qore#9575)
    */
    DLLLOCAL bool transactionLost() const {
        return tx_lost;
    }

    //! raises DBI:PGSQL:CONNECTION-ERROR and returns -1 if a transaction was lost with its session and has not been
    //! ended: the work of a path that does not go through the statement code (native COPY) would run on the new idle
    //! session and be committed on its own (qore#9575, qore#9602)
    DLLLOCAL int refuseIfTransactionLost(ExceptionSink* xsink) const {
        if (!tx_lost) {
            return 0;
        }
        doLostConnectionError(true, nullptr, xsink);
        return -1;
    }

    //! replaces a lost session with a new one, as PQreset() does; the caller checks the status afterwards
    /** The wait is limited while limit_wait is set; the connection is closed when the time is over
    */
    DLLLOCAL void resetConnection();

    //! ends a lost transaction at the caller's request (rollback()): if the send that found the loss did not reset the
    //! connection (a native COPY or a session setting), it is reset now, so that the caller's next statement has a
    //! session (qore#9602)
    /** @return 0 for success, -1 if the sandbox refused the reconnect or the session could not be restored */
    DLLLOCAL int endLostTransaction(ExceptionSink* xsink);

    //! returns true if the server commits a statement on its own, as it has no transaction open
    /** Only the server's report counts, which must be read before the statement is sent: the datasource can believe that
        it is in a transaction when the server is idle, as the core sends no BEGIN for an SQLStatement and for the
        select methods (qore#9575)
    */
    DLLLOCAL bool statementCommits() const {
        return pc && PQtransactionStatus(pc) == PQTRANS_IDLE;
    }

    //! records that the server can have committed a statement on its own in the datasource's transaction
    /** The rollback of the transaction does not undo it, so until the transaction ends each exception has
        PGSQL_COMMIT_OUTCOME_UNKNOWN.  In autocommit mode there is no such transaction
    */
    DLLLOCAL void setPartlyCommitted() {
        if (!ds->getAutoCommit()) {
            tx_partly_committed = true;
        }
    }

    //! returns true if the server can have committed a part of the datasource's open transaction
    DLLLOCAL bool partlyCommitted() const {
        return tx_partly_committed && datasourceInTransaction();
    }

    //! returns true if the datasource counts as in a transaction, whatever the server reports
    DLLLOCAL bool datasourceInTransaction() const {
        return ds->isInTransaction() || ds->activeTransaction();
    }

    //! marks the current exception if the server can have committed a part of the datasource's open transaction
    DLLLOCAL void markIfPartlyCommitted(ExceptionSink* xsink) const {
        if (partlyCommitted()) {
            markCommitOutcomeUnknown(xsink);
        }
    }

    //! returns true if the datasource is in autocommit mode
    DLLLOCAL bool autoCommit() const {
        return ds->getAutoCommit();
    }

    //! returns true if the server can have received the last command, also if no answer to it was read
    DLLLOCAL bool commandSent() const {
        return command_sent;
    }

    //! records that the transaction was lost with its session
    DLLLOCAL void setTransactionLost(bool lost) {
        tx_lost = lost;
    }

    //! returns the exception argument for a result: its SQLSTATE and its primary message, with the connection's
    //! values masked
    DLLLOCAL QoreHashNode* getExceptionArg(const PGresult *res, ExceptionSink *xsink) const;

    DLLLOCAL void doLostConnectionError(bool in_trans, const PGresult *res, ExceptionSink* xsink) const;
    //! raises the exception for a connection lost during a COMMIT or, with @a prepare, a PREPARE TRANSACTION
    DLLLOCAL void doLostCommitError(bool prepare, const PGresult *res, ExceptionSink* xsink) const;

    //! raises the exception for a COMMIT or PREPARE TRANSACTION that the server answered with a rollback (qore#9797)
    DLLLOCAL void doRefusedCommitError(bool prepare, const PGresult* res, ExceptionSink* xsink) const;

    //! adds PGSQL_COMMIT_OUTCOME_UNKNOWN to the argument of the current exception and of those chained to it
    /** Each has the key, as a caller can judge them one by one.  An exception can come from the core (ex: a cancelled
        thread) and its argument cannot be changed there, so they are raised again with their codes and descriptions; an
        argument that is not a hash is kept as the value of the key "arg"
    */
    DLLLOCAL static void markCommitOutcomeUnknown(ExceptionSink* xsink);

    //! Checks a reconnect that the driver makes itself (PQreset()) against the sandbox before it is made
    /** libpq reconnects without Datasource::open(), which checks a connection against the sandbox; the reconnect is
        checked with the policies in force now by qore_dbi_check_reconnect() (qore#8669).  When it is refused, the
        exception is raised, the connection is left as it is (no reconnect is made), and the connection is aborted
        when the driver call ends (QorePGAbortGuard), so that its next use reopens it with Datasource::open(), which
        checks it again.  The connection is not aborted here: the objects of the driver call, which the abort
        deletes, are still in use.

        @return 0 if the driver may reconnect, -1 if not (exception raised)
    */
    DLLLOCAL int checkReconnect(ExceptionSink* xsink);

    //! returns true if the connection must be aborted when the driver call ends
    DLLLOCAL bool abortPending() const {
        return abort_pending;
    }

private:
    //! Sets the values that are masked in messages from the datasource's values
    DLLLOCAL void initSecrets();

    //! Adds the values that libpq used for the connection (ex: the user name from the environment or the system)
    DLLLOCAL void addConnectionSecrets();

    //! Sets the session's zone to the given zone
    /** @return 0 for success, -1 for error (exception raised)
    */
    DLLLOCAL int applySessionTimeZone(const QorePGTimeZoneSpec& spec, ExceptionSink* xsink);
};

//! Aborts a connection that cannot be reused when the driver call ends
/** Placed at the start of every driver method that runs SQL on an open connection; the abort closes the connection
    and the statements prepared on it, which deletes the driver's objects (the connection and the statements), so it
    is made only once the driver call no longer uses them (qore#8669)
*/
class QorePGAbortGuard {
public:
    DLLLOCAL QorePGAbortGuard(Datasource* ds, ExceptionSink* xsink) : ds(ds), xsink(xsink) {
    }

    DLLLOCAL ~QorePGAbortGuard() {
        QorePGConnection* pc = ds->getPrivateData<QorePGConnection>();
        // a refusal while the datasource is opened fails the open, which deletes the connection
        if (pc && pc->abortPending() && ds->isOpen()) {
            try {
                // deletes the connection
                ds->connectionAborted(xsink);
            } catch (const std::bad_alloc&) {
                xsink->outOfMemory();
            }
        }
    }

    QorePGAbortGuard(const QorePGAbortGuard&) = delete;
    QorePGAbortGuard& operator=(const QorePGAbortGuard&) = delete;

private:
    Datasource* ds;
    ExceptionSink* xsink;
};

#ifdef HAVE_ARPA_INET_H
#include <arpa/inet.h>
#endif

#ifdef HAVE_NETINET_IN_H
#include <netinet/in.h>
#endif

union parambuf {
    bool b;
    short i2;
    int i4;
    int64 i8;
    double f8;
    char* str;
    void* ptr;
    qore_pg_numeric_out* num;
    qore_pg_interval iv;

    DLLLOCAL void assign(short i) {
        i2 = htons(i);
    }
    DLLLOCAL void assign(int i) {
        i4 = htonl(i);
    }
    DLLLOCAL void assign(int64 i) {
        i8 = i8MSB(i);
    }
    DLLLOCAL void assign(double f) {
        f8 = f8MSB(f);
    }
};

class parambuf_list_t : public safe_dslist<parambuf *> {
public:
    DLLLOCAL ~parambuf_list_t() {
        std::for_each(begin(), end(), simple_delete<parambuf>());
    }
};

//! Transaction-control classification for statement execution (qore#9575)
enum class QpgTxControl : unsigned char {
    None = 0,
    Commit,
    //! COMMIT PREPARED acts on another transaction, never on this session's local transaction
    CommitPrepared,
    //! a ROLLBACK that ends the whole transaction (not ROLLBACK TO SAVEPOINT or ROLLBACK PREPARED)
    Rollback,
    //! PREPARE TRANSACTION
    Prepare,
    Other,
};

//! The key in an exception's argument that says that the server may have committed; its value is always true
#define PGSQL_COMMIT_OUTCOME_UNKNOWN "commit_outcome_unknown"

class QorePgsqlStatement {
protected:
    DLLLOCAL static qore_pg_data_map_t data_map;
    DLLLOCAL static qore_pg_array_data_map_t array_data_map;

    PGresult* res;
    //! Preserved PQcmdTuples() count when rows were collected into a single PGresult via PQcopyResult (qore#10298)
    int cmd_tuples = -1;
    int nParams, allocated;
    //! the number of %d and %s markers in the SQL text parsed last; their values are written into the text
    int text_markers = 0;
    Oid *paramTypes;
    char **paramValues;
    int *paramLengths, *paramFormats;
    int *paramArray;
    parambuf_list_t parambuf_list;
    QorePGConnection *conn;
    const QoreEncoding *enc;
    //! expected array size for array bind validation; -1 = not yet set
    int array_size;
    //! true if the number of fractional digits of money values was read for the values bound
    bool money_frac_digits_read = false;
    //! true if a select method of the datasource executes the statement, see recordCommitted()
    bool select_method = false;
    //! A result can outlive the call that committed its statement, including across SQLStatement fetches.
    bool result_committed = false;

    DLLLOCAL QoreValue getValue(int row, int col, ExceptionSink *xsink);
    // returns 0 for OK, -1 for error
    DLLLOCAL int parse(QoreString *str, const QoreListNode *args, ExceptionSink *xsink);

    //! parses the SQL text: the %d and %s markers take their values from args, the placeholders from pvalues
    /** @param pvalues the values of the placeholders, in their order; a placeholder without a value is bound as NULL
    */
    DLLLOCAL int parse(QoreString* str, const QoreListNode* args, const QoreListNode* pvalues, ExceptionSink* xsink);

    DLLLOCAL int parseIntern(QoreString* str, const QoreListNode* args, bool use_pvalues,
        const QoreListNode* pvalues, ExceptionSink* xsink);
    DLLLOCAL int add(QoreValue v, ExceptionSink *xsink);
    //! binds an int, float or number value as a money value; returns 0 for OK, -1 for error
    DLLLOCAL int addMoney(QoreValue v, parambuf* pb, ExceptionSink* xsink);
    //! reads the number of fractional digits of money values if the result has money columns
    DLLLOCAL int checkResultMoney(ExceptionSink* xsink);
    //! converts binary values of columns whose type OID is not decoded natively into their PostgreSQL text form (qore#10280)
    DLLLOCAL int checkResultUnknownTypes(ExceptionSink* xsink);
    //! returns true if the driver decodes \a oid natively (scalar, extension, or array)
    DLLLOCAL bool isKnownType(Oid oid) const;
    //! pre-converted text values for columns whose type OID is not decoded natively (qore#10280)
    static constexpr size_t MaxUnknownRecordTextSize = 64 * 1024 * 1024;
    enum class UnknownSlotKind : uint8_t {
        Null = 0,
        Text = 1,
        Record = 2,
        RecordArray = 3,
    };
    struct UnknownValueSlot {
        int index = -1;
        UnknownSlotKind kind = UnknownSlotKind::Null;
    };
    struct UnknownRecordNode {
        std::vector<UnknownValueSlot> fields;
    };
    struct UnknownArrayCell {
        std::vector<int> dims;
        std::vector<int> lbounds;
        std::vector<UnknownValueSlot> elements;
    };
    struct UnknownColumnData {
        bool is_array = false;
        //! indexed by row (for scalar columns)
        std::vector<UnknownValueSlot> scalar_rows;
        //! indexed by row (for array columns)
        std::vector<UnknownArrayCell> array_rows;
    };
    std::unordered_map<int, UnknownColumnData> unknown_cols;
    std::vector<std::string> unknown_texts;
    std::vector<UnknownRecordNode> unknown_records;
    std::vector<UnknownArrayCell> unknown_record_arrays;

    DLLLOCAL QoreStringNode* formatUnknownSlot(const UnknownValueSlot& slot, ExceptionSink* xsink) const;
    DLLLOCAL int formatUnknownRecord(const UnknownRecordNode& rec, std::string& out, ExceptionSink* xsink) const;
    DLLLOCAL int formatUnknownRecordArray(const UnknownArrayCell& cell, size_t dim_idx, size_t& elem_idx,
        std::string& out, ExceptionSink* xsink) const;
    DLLLOCAL QoreListNode* buildUnknownArrayList(const UnknownArrayCell& cell, size_t dim_idx, size_t& elem_idx,
        ExceptionSink* xsink) const;
    DLLLOCAL QoreListNode* getArray(int type, qore_pg_data_func_t func, char *&array_data, int current, int ndim, int dim[]);
    DLLLOCAL void reset();

    //! frees the parameters of the last bind
    DLLLOCAL void resetParams();
    DLLLOCAL QoreHashNode* getSingleRowIntern(ExceptionSink* xsink, int row = 0);
    //! Returns true if any column in res requires server-side follow-up (money or unknown type OID)
    DLLLOCAL bool needsServerFollowup() const;
    //! executes a command; an error after which the server may have committed is marked in the exception
    DLLLOCAL int execIntern(const char* sql, ExceptionSink* xsink, QpgTxControl tx_ctrl = QpgTxControl::None,
        QorePgsqlPreparedStatement* stream_stmt = nullptr);
    //! records that the server can have committed the statement on its own
    /** A select method starts no transaction of the datasource, so outside one its statement is no part of any, and a
        record would mark the work of the next user of a pooled connection.  Any other statement is recorded also when
        the datasource does not count as in a transaction yet: it does as soon as the driver returns
    */
    DLLLOCAL void recordCommitted() {
        if (!select_method || conn->datasourceInTransaction()) {
            conn->setPartlyCommitted();
        }
    }
    //! executes a command for execIntern()
    /** @param outcome_unknown set to true when an error is returned and the server may have committed: the command
        commits, the server can have received it, and no answer says that it failed
    */
    DLLLOCAL int execCommand(const char* sql, ExceptionSink* xsink, QpgTxControl tx_ctrl, bool& outcome_unknown,
        QorePgsqlPreparedStatement* stream_stmt = nullptr);
    DLLLOCAL void setupColumnNames(strvec_t& cvec, int num_columns);

public:
    //! Keep the original result error and warn the caller that repeating the statement can repeat its writes.
    class ResultGuard {
        ExceptionSink* xsink;
        bool committed;

    public:
        DLLLOCAL ResultGuard(const QorePgsqlStatement& stmt, ExceptionSink* xsink)
                : xsink(xsink), committed(stmt.result_committed || stmt.conn->partlyCommitted()) {
        }

        DLLLOCAL ~ResultGuard() {
            if (committed && *xsink) {
                QorePGConnection::markCommitOutcomeUnknown(xsink);
            }
        }
    };

    //! the statement is executed by a select method of the datasource, which starts no transaction
    DLLLOCAL void setSelectMethod() {
        select_method = true;
    }

    DLLLOCAL static qore_pg_array_type_map_t array_type_map;

    DLLLOCAL QorePgsqlStatement(QorePGConnection *r_conn, const QoreEncoding *r_enc);
    DLLLOCAL QorePgsqlStatement(Datasource* ds);
    DLLLOCAL ~QorePgsqlStatement();

    // returns 0 for OK, -1 for error
    DLLLOCAL int exec(const QoreString *str, const QoreListNode *args, ExceptionSink *xsink);

    // returns 0 for OK, -1 for error
    DLLLOCAL int exec(const char* cmd, ExceptionSink* xsink, QpgTxControl tx_ctrl = QpgTxControl::None);

    DLLLOCAL void setupColumns(QoreHashNode& h, strvec_t& cvec, int num_columns);
    DLLLOCAL QoreHashNode* getOutputHash(ExceptionSink* xsink, bool cols = false, int* start = 0, int maxrows = -1);
#if defined(QDBI_METHOD_SELECT_COLUMNAR) || defined(QDBI_METHOD_STMT_FETCH_COLUMNAR)
    DLLLOCAL QoreColumnarResult* getOutputColumnar(ExceptionSink* xsink, bool cols = false, int* start = 0,
        int maxrows = -1);
#endif
    DLLLOCAL QoreListNode* getOutputList(ExceptionSink* xsink, int* start = 0, int maxrows = -1);

    DLLLOCAL QoreHashNode* getSingleRow(ExceptionSink *xsink, int row = 0);
    DLLLOCAL int rowsAffected();
    DLLLOCAL bool hasResultData();
    DLLLOCAL bool checkIntegerDateTimes(ExceptionSink *xsink);
    DLLLOCAL QoreHashNode* describe(ExceptionSink* xsink);

    // static functions
    DLLLOCAL static void static_init();
};

class QorePgsqlPreparedStatement : public QorePgsqlStatement {
protected:
    //! the SQL text in the encoding of the connection, as it was prepared; parsed for each execution
    QoreString* sql;
    //! the arguments given to prepare(): the values of all value markers, in their order
    QoreListNode* targs;
    //! the arguments given to bind(): the values of the placeholders, in their order
    QoreListNode* bargs = nullptr;
    // current row
    int crow;
    bool do_parse;

    //! parses a copy of the SQL text into the given text and statement and binds the values of the placeholders
    /** the values are those of bind() if it was called, else those of prepare(); a placeholder without a value is
        bound as NULL
    */
    DLLLOCAL int bindValues(QorePgsqlPreparedStatement& target, QoreString& text, ExceptionSink* xsink) const;
    //! streaming state (qore#10298)
    bool stream_active = false;
    bool stream_dropped_rows = false;
    uint64_t stream_received_bytes = 0;
    int64 stream_total_rows = 0;
    bool stream_in_tx = false;
    bool stream_error = false;
    std::string stream_error_msg;

    DLLLOCAL int prepareIntern(const QoreListNode* args, ExceptionSink* xsink);
    //! Pulls the next chunk from an active stream: returns 1 if rows arrived, 0 on clean EOF, -1 on error.
    //! If append_to_res is false, replaces res with the new chunk; if true, copies rows into a single collected res.
    DLLLOCAL int pullNextStreamChunk(bool append_to_res, ExceptionSink* xsink);
    //! Ensures at least needed_rows are buffered starting from crow (or all rows if needed_rows < 0)
    DLLLOCAL int ensureStreamRows(int needed_rows, ExceptionSink* xsink);
    //! Raises DBI:PGSQL:STREAM-ERROR if stream_error is set
    DLLLOCAL bool checkStreamError(ExceptionSink* xsink) const {
        if (stream_error) {
            xsink->raiseException("DBI:PGSQL:STREAM-ERROR", "%s",
                stream_error_msg.empty() ? "streaming statement ended with an error" : stream_error_msg.c_str());
            return true;
        }
        return false;
    }

public:
    DLLLOCAL QorePgsqlPreparedStatement(Datasource* ds) : QorePgsqlStatement(ds), sql(0), targs(0), crow(-1),
            do_parse(false) {
    }

    DLLLOCAL ~QorePgsqlPreparedStatement() {
        if (stream_active) {
            conn->closeActiveStream(this, stream_in_tx);
            stream_active = false;
        }
        assert(!sql);
    }

    //! Marks stream started with initial received bytes, row count, and transaction state
    DLLLOCAL void beginStream(uint64_t initial_bytes, int initial_rows, bool in_tx) {
        stream_active = true;
        stream_dropped_rows = false;
        stream_received_bytes = initial_bytes;
        stream_total_rows = initial_rows;
        stream_in_tx = in_tx;
        stream_error = false;
        stream_error_msg.clear();
        conn->setActiveStream(this);
    }

    //! Detaches from connection on reset/destruction; marks stream ended with error so next() never reports EOF
    DLLLOCAL void detachStream() {
        if (stream_active) {
            stream_active = false;
            stream_error = true;
            if (stream_error_msg.empty()) {
                stream_error_msg = "PostgreSQL connection was reset or closed while streaming";
            }
        }
    }

    //! Materializes all remaining chunks of this active stream into a single PGresult (under max_response_size)
    DLLLOCAL int materializeStream(ExceptionSink* xsink);

    // returns 0 for OK, -1 for error
    DLLLOCAL int prepare(const QoreString& sql, const QoreListNode* args, bool n_parse, ExceptionSink* xsink);
    DLLLOCAL int bind(const QoreListNode& l, ExceptionSink* xsink);
    DLLLOCAL int execDescribe(ExceptionSink* xsink);
    DLLLOCAL int exec(ExceptionSink* xsink);
    DLLLOCAL int rowsAffected(ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* getOutput(ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* getOutputRows(ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* fetchRow(ExceptionSink* xsink);
    DLLLOCAL QoreListNode* fetchRows(int rows, ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* fetchColumns(int rows, ExceptionSink* xsink);
#ifdef QDBI_METHOD_STMT_FETCH_COLUMNAR
    DLLLOCAL QoreColumnarResult* fetchColumnar(int rows, ExceptionSink* xsink);
#endif
    DLLLOCAL bool next(ExceptionSink* xsink);

    DLLLOCAL void reset(ExceptionSink *xsink);
};

class QorePGBindArray {
private:
    int ndim;
    //! the bytes written and allocated; never more than QPG_MAX_FIELD_SIZE
    size_t size, allocated;
    int dim[MAXDIM];
    //! what the elements of each dimension are: not seen yet, lists or values
    enum : unsigned char { LK_NONE = 0, LK_LIST, LK_VALUE };
    unsigned char level_kind[MAXDIM] = {};
    char *ptr;
    qore_pg_array_header *hdr;
    qore_type_t type;
    int oid, arrayoid, format;
    QorePGConnection *conn;

    // returns -1 for exception, 0 for OK
    DLLLOCAL int check_type(QoreValue n, ExceptionSink *xsink);
    // returns -1 for exception, 0 for OK
    DLLLOCAL int check_oid(const QoreHashNode *h, ExceptionSink *xsink);
    // returns -1 for exception, 0 for OK
    DLLLOCAL int new_dimension(const QoreListNode *l, int current, ExceptionSink *xsink);
    // returns -1 for exception, 0 for OK
    DLLLOCAL int process_list(const QoreListNode *l, int current, const QoreEncoding *enc, ExceptionSink *xsink);
    // returns -1 for exception, 0 for OK
    DLLLOCAL int bind(QoreValue n, const QoreEncoding *enc, ExceptionSink *xsink);
    //! makes room for an element of \a len bytes (-1 for NULL) and writes its length; returns -1 for exception
    DLLLOCAL int check_size(int64 len, ExceptionSink* xsink);

public:
    DLLLOCAL QorePGBindArray(QorePGConnection *r_conn);
    DLLLOCAL ~QorePGBindArray();
    // returns -1 for exception, 0 for OK
    DLLLOCAL int create_data(const QoreListNode *l, int current, const QoreEncoding *enc, ExceptionSink *xsink);
    DLLLOCAL int getOid() const;
    DLLLOCAL int getArrayOid() const;
    DLLLOCAL int getSize() const;
    DLLLOCAL int getFormat() const { return format; }
    DLLLOCAL qore_pg_array_header *getHeader();
    //! true when the array has no element (every list of a dimension is empty); it is bound as an empty array
    DLLLOCAL bool isEmpty() const { return !hdr; }
};

#endif
