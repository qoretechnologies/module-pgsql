/*  pgsql-redact.cpp Copyright (C) 2026 Qore Technologies, s.r.o.

    Unit tests of the masking of connection values in libpq and server messages (src/PgsqlRedact.h, qore#6992); the
    header has no dependencies, so the test needs neither Qore nor libpq.  Run by pgsql-redact.qtest.
*/

#include "../src/PgsqlRedact.h"

#include <cstdio>
#include <string>

using namespace qore_pgsql_redact;

static int failures = 0;
static int checks = 0;

static void check(const char* user, const char* pass, const char* db, const char* host, int port,
        const std::string& in, const std::string& expected, const char* label) {
    ++checks;
    std::string text = in;
    redact(text, get_secrets(user, pass, db, host, port));
    if (text != expected) {
        ++failures;
        printf("FAILED: %s\n  input:    %s\n  expected: %s\n  actual:   %s\n", label, in.c_str(), expected.c_str(),
            text.c_str());
    }
}

static void check_bool(bool value, bool expected, const char* label) {
    ++checks;
    if (value != expected) {
        ++failures;
        printf("FAILED: %s: expected %d, got %d\n", label, expected, value);
    }
}

int main() {
    // libpq connection errors (qore#6992): the role, the database and the host are masked, the rest is kept
    check("QoreRole", "Secret123x", "qore_db", "127.0.0.1", 5432,
        "connection to server at \"127.0.0.1\", port 5432 failed: FATAL:  password authentication failed for user "
        "\"QoreRole\"",
        "connection to server at \"****\", port 5432 failed: FATAL:  password authentication failed for user "
        "\"****\"", "wrong password");
    check("QoreRole", "Secret123x", "qore_db", "db.example.com", 5432,
        "connection to server at \"db.example.com\" (10.1.2.3), port 5432 failed: FATAL:  database \"qore_db\" does "
        "not exist",
        "connection to server at \"****\" (10.1.2.3), port 5432 failed: FATAL:  database \"****\" does not exist",
        "unknown database; the resolved address is not a datasource value");
    check("QoreRole", "Secret123x", "qore_db", "nohost.invalid", 5432,
        "could not translate host name \"nohost.invalid\" to address: Name or service not known",
        "could not translate host name \"****\" to address: Name or service not known", "unresolvable host");
    check("QoreRole", "Secret123x", "qore_db", "/var/run/postgresql", 5432,
        "connection to server on socket \"/var/run/postgresql/.s.PGSQL.5432\" failed: FATAL:  role \"QoreRole\" "
        "does not exist",
        "connection to server on socket \"****/.s.PGSQL.5432\" failed: FATAL:  role \"****\" does not exist",
        "socket directory");

    // the host with its port, and every host of a multi-host list
    check("u", "x", "d", "pg1.local,pg2.local", 6543, "pg1.local:6543 pg2.local:6543 pg2.local port 6543",
        "**** **** **** port 6543", "multi-host list and host:port");
    check("u", "x", "d", "fe80::1", 5432, "[fe80::1]:5432 fe80::1", "**** ****", "IPv6 host");
    // a host is matched as a whole host name or address
    check("u", "x", "d", "10.0.0.1", 5432, "10.0.0.12 110.0.0.1 10.0.0.1.5 (10.0.0.1)",
        "10.0.0.12 110.0.0.1 10.0.0.1.5 (****)", "host as a whole address");
    check("u", "x", "d", "db", 5432, "db.internal db-2 \"db\" DB", "db.internal db-2 \"****\" ****",
        "host name case-insensitive, whole names");
    // a port on its own is not masked
    check("u", "x", "d", "h1", 5432, "port 5432", "port 5432", "bare port");

    // the user name and the database: case-insensitive, whole identifiers
    check("QoreRole", "x", "Qore_DB", NULL, 0,
        "relation \"qorerole.t\" does not exist; QOREROLE QoreRoleX xQoreRole qore_db.public.t",
        "relation \"****.t\" does not exist; **** QoreRoleX xQoreRole ****.public.t", "names case-insensitive");
    check("u$1", "x", "d", NULL, 0, "u$1 u$12 au$1", "**** u$12 au$1", "$ is an identifier character");
    // a name with a double quote is also matched with the quote doubled, as the server quotes it
    check("a\"b", "x", "d", NULL, 0, "role \"a\"b\" and \"a\"\"b\"", "role \"****\" and \"****\"", "quoted name");
    // non-ASCII bytes are identifier characters
    check("rol", "x", "d", NULL, 0, "rol\xc3\xa9 rol", "rol\xc3\xa9 ****", "non-ASCII identifier characters");

    // a password that is unlikely to be template text is matched exactly, as a whole name
    check("scott", "Tiger123", "orcl", NULL, 0, "x Tiger123 (\"Tiger123\") xTiger123 Tiger1234 TIGER123",
        "x **** (\"****\") xTiger123 Tiger1234 TIGER123", "password exact, whole name");
    // documented limit: a password is matched as a whole name only, so inside a longer token it stays visible
    check("scott", "Tiger123", "orcl", NULL, 0, "token xTiger123y Tiger123_x", "token xTiger123y Tiger123_x",
        "password inside a longer token is not masked (documented limit)");

    // a password that may be template text is not masked, as the mask would show it
    check("scott", "password", "orcl", NULL, 0, "password authentication failed", "password authentication failed",
        "password of template text");
    check("scott", "5432", "orcl", NULL, 0, "port 5432", "port 5432", "short numeric password");
    check("scott", "Summer_2024", "orcl", NULL, 0, "Summer_2024", "Summer_2024", "password with no mixed run");
    check_bool(password_maskable("Tiger123"), true, "maskable password");
    check_bool(password_maskable("Tiger12"), false, "short password");
    check_bool(password_maskable("authentication"), false, "letters only");
    check_bool(password_maskable("127.0.0.1"), false, "digits and punctuation");
    check_bool(password_maskable("ab-cd-12-x9"), true, "a run with letters and digits");

    // a name longer than 63 bytes is also matched as the server truncates it (NAMEDATALEN - 1)
    {
        std::string role70 = "QoreLongRole_" + std::string(57, 'r');
        std::string trunc = role70.substr(0, 63);
        check(role70.c_str(), "x", "d", NULL, 0, "password authentication failed for user \"" + trunc + "\"",
            "password authentication failed for user \"****\"", "role truncated to 63 bytes");
        check("u", "x", role70.c_str(), NULL, 0, "database \"" + trunc + "\" does not exist",
            "database \"****\" does not exist", "database truncated to 63 bytes");
        check(role70.c_str(), "x", "d", NULL, 0, role70 + " " + trunc + "x", "**** " + trunc + "x",
            "a longer name with the truncated prefix is not masked");
        // a multibyte character across the limit: cut before it (identifiers) or within it (startup packet)
        std::string mb = std::string(62, 'a') + "\xc3\xa9" + "tail";
        std::string cut_char = mb.substr(0, 62);
        std::string cut_byte = mb.substr(0, 63);
        check(mb.c_str(), "x", "d", NULL, 0, "role \"" + cut_char + "\" / \"" + cut_byte + "\"",
            "role \"****\" / \"****\"", "multibyte name truncated at a character or byte boundary");
        check_bool(utf8_clip(mb, 63) == cut_char, true, "utf8_clip() cuts at a character boundary");
        check_bool(utf8_clip("short", 63) == "short", true, "utf8_clip() keeps a short value");
        // exactly 63 bytes: no truncated form is needed
        std::string role63 = std::string(63, 'q');
        check(role63.c_str(), "x", "d", NULL, 0, role63 + " " + role63.substr(0, 62), "**** " + role63.substr(0, 62),
            "a 63-byte name is not truncated");
    }

    // overlapping and adjacent values are masked as one run
    check("foo-bar", "x", "bar-baz", NULL, 0, "foo-bar-baz", "****", "overlapping values");
    check("ab", "x", "cd", "h", 0, "\"ab\"\"cd\"", "\"****\"\"****\"", "adjacent values");

    // empty and missing values mask nothing
    check(NULL, NULL, NULL, NULL, 0, "nothing to mask", "nothing to mask", "no values");
    check("", "", "", "", 0, "nothing to mask", "nothing to mask", "empty values");
    check("user", "x", "db", NULL, 0, "", "", "empty text");

    printf("%d checks, %d failures\n", checks, failures);
    if (failures) {
        return 1;
    }
    printf("all redaction checks passed\n");
    return 0;
}
