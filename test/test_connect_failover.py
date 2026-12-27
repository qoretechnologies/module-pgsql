#!/usr/bin/env python3
# Copyright 2026 Qore Technologies, s.r.o.
"""Exercise real libpq connections with owned, event-driven loopback servers.

QORE_MODULE_DIR selects the module under test. QORE_TEST_COMMAND can prefix qore
with Valgrind. QORE_DB_CONNSTR_PGSQL enables the real PostgreSQL integration case.
No production configuration, firewall rules or credentials are changed.
"""
import ctypes
import ctypes.util
import errno
import json
import os
import re
import shlex
import socket
import struct
import subprocess
import sys
import threading
import time
import tempfile
import unittest
from pathlib import Path


def error_codes(text):
    """The exception codes in the output of a child: the rest of it can hold the connection string."""
    return re.findall(r'^(DBI:PGSQL:(?:ARRAY-BIND-ERROR|ARRAY-ERROR|BIND-ERROR|CONNECTION-ERROR|COPY-ERROR|ENCODING-ERROR|ERROR|EXEC-EXCEPTION|TIMEZONE-ERROR|TYPE-ERROR|UNKNOWN-CHARACTER-SET)|DATASOURCE-PARSE-ERROR|PARSE-ERROR|PARSE-EXCEPTION|LOAD-MODULE-ERROR): ', text, re.M)


KNOWN_DIAGNOSTIC_PHRASES = (
    'timeout expired',
    'Connection refused',
    'Operation timed out',
    'Network is unreachable',
    'No route to host',
    'server closed the connection unexpectedly',
    'could not translate host name',
    'could not match',
    'fixture authentication refused',
    'password authentication failed',
    'no password supplied',
    'is not permitted to log in',
    'does not exist',
    'session is not read-only',
    'session is not read-write',
    'server is not in hot standby mode',
    'could not make a writable connection',
    'no suitable server found',
    'too many clients already',
    'the database system is starting up',
    'the database system is shutting down',
    'the database system is in recovery mode',
    'SSL connection is required',
    'error waiting for the connection',
)


def masked_desc(desc):
    """Emit only known fixed diagnostic phrases so no address, port, user, password, or database can ever leak."""
    if not isinstance(desc, str):
        return desc
    matched = [phrase for phrase in KNOWN_DIAGNOSTIC_PHRASES if phrase in desc]
    return '; '.join(matched) if matched else '<redacted diagnostic>'


def masked_result(result):
    """A result to show in a failed assertion, keeping the error description with address, port, user and db masked."""
    masked = dict(result)
    if 'desc' in masked:
        masked['desc'] = masked_desc(masked['desc'])
    return masked


def without_desc(result):
    """Strip the description for exact equality comparisons against expected query results."""
    return {key: value for key, value in result.items() if key != 'desc'}


QORE_HEADER = r'''%modern
%try-module json
%define MissingJson
%endtry
%ifdef MissingJson
printf("SKIP_JSON\n");
%else
'''

QORE = QORE_HEADER + r'''%requires pgsql
hash<auto> config = parse_datasource(ENV.QORE_DB_CONNSTR_PGSQL ?? "pgsql:nobody@nothing");
config -= "host";
config -= "port";
config.options = {"connect-timeout": int(ENV.PGSQL_TEST_TIMEOUT ?? "1")};
if (ENV.PGSQL_TEST_HOST) {
    config.host = ENV.PGSQL_TEST_HOST;
}
try {
    Datasource ds(config);
    ds.open();
    on_exit ds.rollback();
    hash<auto> result = ds.selectRow("select 42 as answer");
    ds.rollback();
    if (ENV.PGSQL_TEST_REOPEN) {
        ds.close();
        ds.open();
        result = ds.selectRow("select 42 as answer");
    }
    if (ENV.PGSQL_TEST_APPNAME) {
        result = ds.selectRow("select current_setting('application_name') as application_name");
    }
    printf("CONNECT_RESULT %s\n", make_json(result));
} catch (hash<ExceptionInfo> ex) {
    printf("CONNECT_RESULT %s\n", make_json({"err": ex.err, "desc": ex.desc, "state": ex.arg.alterr}));
}
%endif
'''


class Listener:
    """Accept silently, or send a PostgreSQL authentication rejection."""

    def __init__(self, reject=False, host='127.0.0.1', port=0, state='28P01'):
        self.reject = reject
        self.state = state
        self.host = host
        self.socket = socket.socket(socket.AF_INET6 if ':' in host else socket.AF_INET)
        try:
            self.socket.bind((host, port))
            self.socket.listen()
        except BaseException:
            self.socket.close()
            raise
        self.port = self.socket.getsockname()[1]
        self.stopping = threading.Event()
        self.connections = []
        self.errors = []
        self.thread = threading.Thread(target=self.serve)

    def __enter__(self):
        try:
            self.thread.start()
        except BaseException:
            self.socket.close()
            raise
        return self

    @staticmethod
    def receive(conn, size):
        data = b''
        while len(data) < size:
            part = conn.recv(size - len(data))
            if not part:
                raise EOFError('client closed before its startup message')
            data += part
        return data

    def serve(self):
        try:
            while True:
                conn, _ = self.socket.accept()
                if self.stopping.is_set():
                    conn.close()
                    return
                self.connections.append(conn)
                if self.reject:
                    conn.settimeout(10)
                    while True:
                        size, = struct.unpack('!I', self.receive(conn, 4))
                        if not 8 <= size <= 65536:
                            raise ValueError('invalid startup packet size')
                        packet = self.receive(conn, size - 4)
                        # Reject SSL/GSS negotiation, then read the actual startup packet.
                        if size == 8 and packet in (struct.pack('!I', 80877103),
                                                   struct.pack('!I', 80877104)):
                            conn.sendall(b'N')
                        else:
                            break
                    code = b'C' + self.state.encode('ascii') + b'\0' if self.state else b''
                    fields = (b'SFATAL\0VFATAL\0' + code + b'Mfixture authentication refused\0'
                              b'D53300: arbitrary detail\0Ffixture.c\0L123\0Rreject_login\0\0')
                    conn.sendall(b'E' + struct.pack('!I', len(fields) + 4) + fields)
                    conn.close()
        except Exception as exc:
            self.errors.append(exc)

    def __exit__(self, *exc):
        self.stopping.set()
        try:
            # A sentinel connection ends blocking accept without sleeps or polling.
            with socket.create_connection((self.host, self.port), timeout=5):
                pass
            self.thread.join(15)
            if self.thread.is_alive():
                raise AssertionError('fixture thread did not stop')
            if self.errors:
                raise AssertionError('fixture failed') from self.errors[0]
        finally:
            self.socket.close()
            for conn in self.connections:
                conn.close()


STANDBY_QORE = QORE_HEADER + r'''%requires pgsql
hash<auto> config = parse_datasource(ENV.QORE_DB_CONNSTR_PGSQL);
config.host = "127.0.0.1";
config.port = int(ENV.PGSQL_TEST_PROXY_PORT);
config.options = {"connect-timeout": 10};
Datasource ds(config);
bool in_trans = boolean(ENV.PGSQL_TEST_IN_TRANSACTION);
ds.setAutoCommit(!in_trans);
hash<auto!> result = {};
result.before = ds.selectRow("select pg_backend_pid() as pid").pid;
# a read-only transaction: the server refuses the write with SQLSTATE 25006, as a standby does
if (in_trans) {
    ds.beginTransaction();
    ds.exec("set transaction read only");
} else {
    ds.exec("set default_transaction_read_only = on");
}
try {
    ds.exec("create temporary table standby_read_only_probe (id int)");
    result.refused = False;
} catch (hash<ExceptionInfo> ex) {
    list<auto> errors = ();
    for (*hash<ExceptionInfo> e = ex; e; e = e.next) {
        errors += {"err": e.err, "alterr": e.arg.typeCode() == NT_HASH ? e.arg.alterr : NOTHING};
    }
    result.errors = errors;
}
if (in_trans) {
    ds.rollback();
}
result.after = ds.selectRow("select pg_backend_pid() as pid").pid;
result.read_only = ds.selectRow("select current_setting('default_transaction_read_only') as v").v;
printf("STANDBY_RESULT %s\n", make_json(result));
%endif
'''


class StandbyProxy:
    """Relay connections to the real server; on the first, report the server as a hot standby.

    PostgreSQL reports "in_hot_standby" in a ParameterStatus message at connection time; the proxy adds one, as a
    standby sends it, just before the server's first ReadyForQuery.  Later connections are relayed unchanged.
    """

    def __init__(self, endpoint, inject=True):
        self.endpoint = endpoint
        self.inject = inject
        self.socket = socket.socket()
        try:
            self.socket.bind(('127.0.0.1', 0))
            self.socket.listen()
        except BaseException:
            self.socket.close()
            raise
        self.port = self.socket.getsockname()[1]
        self.stopping = threading.Event()
        self.connections = 0
        self.sockets = []
        self.threads = []
        self.errors = []
        self.thread = threading.Thread(target=self.serve)

    def __enter__(self):
        self.thread.start()
        return self

    def upstream(self):
        host = self.endpoint.get('host')
        if not host or host.startswith('/'):
            path = os.path.join(host or '/var/run/postgresql', '.s.PGSQL.%d' % self.endpoint['port'])
            conn = socket.socket(socket.AF_UNIX)
            conn.connect(path)
            return conn
        return socket.create_connection((host, self.endpoint['port']), timeout=30)

    @staticmethod
    def receive(conn, size):
        data = b''
        while len(data) < size:
            part = conn.recv(size - len(data))
            if not part:
                raise EOFError('peer closed')
            data += part
        return data

    def serve(self):
        try:
            while True:
                client, _ = self.socket.accept()
                if self.stopping.is_set():
                    client.close()
                    return
                self.connections += 1
                server = self.upstream()
                self.sockets += [client, server]
                inject = self.inject and self.connections == 1
                for target, args in ((self.toServer, (client, server)), (self.toClient, (server, client, inject))):
                    thread = threading.Thread(target=target, args=args, daemon=True)
                    self.threads.append(thread)
                    thread.start()
        except Exception as exc:
            self.errors.append(exc)

    def toServer(self, client, server):
        try:
            # the client's SSL or GSS request is answered here: the relay reads and writes plain messages
            while True:
                size, = struct.unpack('!I', self.receive(client, 4))
                packet = self.receive(client, size - 4)
                if size == 8 and packet in (struct.pack('!I', 80877103), struct.pack('!I', 80877104)):
                    client.sendall(b'N')
                    continue
                server.sendall(struct.pack('!I', size) + packet)
                break
            while True:
                data = client.recv(65536)
                if not data:
                    break
                server.sendall(data)
        except (OSError, EOFError):
            pass
        finally:
            try:
                server.shutdown(socket.SHUT_WR)
            except OSError:
                pass

    def toClient(self, server, client, inject):
        try:
            while True:
                kind = self.receive(server, 1)
                size, = struct.unpack('!I', self.receive(server, 4))
                body = self.receive(server, size - 4)
                if inject and kind == b'Z':
                    status = b'in_hot_standby\0on\0'
                    client.sendall(b'S' + struct.pack('!I', len(status) + 4) + status)
                    inject = False
                client.sendall(kind + struct.pack('!I', size) + body)
        except (OSError, EOFError):
            pass
        finally:
            try:
                client.shutdown(socket.SHUT_WR)
            except OSError:
                pass

    def __exit__(self, *exc):
        self.stopping.set()
        try:
            # a sentinel connection ends the blocking accept without sleeps or polling
            with socket.create_connection(('127.0.0.1', self.port), timeout=5):
                pass
            self.thread.join(15)
            if self.thread.is_alive():
                raise AssertionError('proxy thread did not stop')
            if self.errors:
                raise AssertionError('proxy failed') from self.errors[0]
        finally:
            self.socket.close()
            for conn in self.sockets:
                conn.close()
            for thread in self.threads:
                thread.join(15)


class ConnectFailoverTest(unittest.TestCase):
    def connect(self, ports, hosts=None, **overrides):
        env = os.environ.copy()
        for key in ('PGHOST', 'PGHOSTADDR', 'PGPORT', 'PGCONNECT_TIMEOUT', 'PGSERVICE',
                    'PGSERVICEFILE', 'PGTARGETSESSIONATTRS', 'PGLOADBALANCEHOSTS',
                    'PGAPPNAME', 'PGSQL_TEST_HOST', 'PGSQL_TEST_TIMEOUT', 'PGSQL_TEST_REOPEN', 'PGSQL_TEST_APPNAME'):
            env.pop(key, None)
        env.update(PGPORT=','.join(map(str, ports)), PGSSLMODE='prefer', PGGSSENCMODE='disable',
                   PGSQL_TEST_HOST=hosts or ','.join('127.0.0.1' for _ in ports))
        env.update(overrides)
        command = shlex.split(env.get('QORE_TEST_COMMAND', 'qore'))
        completed = subprocess.run(command + ['-b', '--enable-debug', '-l', 'pgsql', '-'],
                                   input=QORE, text=True, env=env, capture_output=True, timeout=90)
        self.assertEqual(0, completed.returncode, error_codes(completed.stderr))
        self.assertEqual(0, len(completed.stderr), error_codes(completed.stderr))
        if completed.stdout.strip() == 'SKIP_JSON':
            self.skipTest('requires the external Qore json module')
        results = [line.removeprefix('CONNECT_RESULT ') for line in completed.stdout.splitlines()
                   if line.startswith('CONNECT_RESULT ')]
        self.assertEqual(1, len(results), error_codes(completed.stdout))
        return json.loads(results[0])

    def assertExactResult(self, expected, result):
        self.assertEqual(expected, without_desc(result), masked_result(result))
        self.assertFalse('desc' in result, masked_result(result))

    def assertRejected(self, result):
        self.assertEqual('DBI:PGSQL:ERROR', result.get('err'), masked_result(result))
        self.assertTrue('fixture authentication refused' in result.get('desc', ''), masked_result(result))

    def test_masked_desc_redacts_endpoint_and_login(self):
        sample = (
            'connection to server at "db.internal" (10.20.30.40), port 5432 failed: Connection refused\n'
            'connection to server on socket "/var/run/postgresql/.s.PGSQL.5432" failed: timeout expired\n'
            'FATAL:  password authentication failed for user "alice"\n'
            'FATAL:  role "bob" is not permitted to log in\n'
            'FATAL:  database "test"MARKER" does not exist\n'
            "host=2001:db8::1 port=6432 user='test\\'MARKER' password=s3cr3t dbname=prod"
        )
        redacted = masked_desc(sample)
        for secret in ('db.internal', '10.20.30.40', '5432', '/var/run/postgresql/.s.PGSQL.5432',
                       'alice', 'bob', 'MARKER', '2001:db8::1', '6432', 's3cr3t', 'prod'):
            self.assertNotIn(secret, redacted)
        for reason in ('Connection refused', 'timeout expired', 'password authentication failed',
                       'is not permitted to log in', 'does not exist'):
            self.assertIn(reason, redacted)
        # Escaped-quote parameter and completely unrecognized text must fall back without leaking markers
        for unknown in ("user='test\\'MARKER'", 'unrecognized diagnostic with SECRET_MARKER'):
            out = masked_desc(unknown)
            self.assertEqual('<redacted diagnostic>', out)
            self.assertNotIn('MARKER', out)

    def test_login_sqlstate(self):
        # Simulate shutdown, crash recovery and startup too, without disturbing a real server.
        # All SQLSTATEs have the same diagnostic so its wording cannot determine the result.
        for state in ('53300', '57P01', '57P02', '57P03', '55000', '28P01', '28000', '3D000', '42501', ''):
            with self.subTest(state=state), Listener(reject=True, state=state) as server:
                result = self.connect([server.port])
                self.assertRejected(result)
                self.assertEqual(state, result.get('state'))
                self.assertTrue(result['desc'].endswith('FATAL:  fixture authentication refused\n'
                                                        'DETAIL:  53300: arbitrary detail'),
                                'the original login diagnostic must be preserved')

    def test_timeout_then_reachable_host(self):
        with Listener() as silent, Listener(reject=True) as target:
            self.assertRejected(self.connect([silent.port, target.port]))
            self.assertEqual(1, len(silent.connections))
            self.assertEqual(1, len(target.connections))

    @unittest.skipUnless(sys.platform.startswith('linux'), 'requires Linux listen backlog semantics')
    def test_tcp_connect_timeout_then_reachable_host(self):
        with socket.socket() as full, Listener(reject=True) as target:
            full.bind(('127.0.0.1', 0))
            full.listen(0)
            # Fill the single pending slot. Linux drops further SYNs until accept() drains it.
            # This reproduces a dropped NodePort without privileged firewall changes or sleeps.
            with socket.create_connection(full.getsockname(), timeout=5):
                start = time.monotonic()
                self.assertRejected(self.connect([full.getsockname()[1], target.port]))
                self.assertGreaterEqual(time.monotonic() - start, 1)
                self.assertEqual(1, len(target.connections))

    def test_each_host_gets_a_timeout(self):
        with Listener() as first, Listener() as second:
            start = time.monotonic()
            result = self.connect([first.port, second.port])
            self.assertEqual('DBI:PGSQL:ERROR', result.get('err'), masked_result(result))
            self.assertTrue('timeout expired' in result.get('desc', ''), masked_result(result))
            self.assertGreaterEqual(time.monotonic() - start, 2)
            self.assertEqual(1, len(first.connections))
            self.assertEqual(1, len(second.connections))

    def test_two_timeouts_then_reachable_host(self):
        with Listener() as first, Listener() as second, Listener(reject=True) as target:
            self.assertRejected(self.connect([first.port, second.port, target.port]))
            self.assertEqual(1, len(first.connections))
            self.assertEqual(1, len(second.connections))
            self.assertEqual(1, len(target.connections))

    def test_refused_then_timeout_then_reachable_host(self):
        with socket.socket() as refused, Listener() as silent, Listener(reject=True) as target:
            # Reserve a port without listening; connection refusal is deterministic.
            refused.bind(('127.0.0.1', 0))
            self.assertRejected(self.connect([refused.getsockname()[1], silent.port, target.port]))
            self.assertEqual(1, len(silent.connections))
            self.assertEqual(1, len(target.connections))

    def test_duplicate_endpoints_are_bounded(self):
        with Listener() as silent, Listener(reject=True) as target:
            self.assertRejected(self.connect([silent.port, silent.port, target.port]))
            self.assertEqual(2, len(silent.connections))

    def test_authentication_failure_does_not_fall_through(self):
        with Listener(reject=True) as first, Listener() as second:
            self.assertRejected(self.connect([first.port, second.port]))
            self.assertEqual(0, len(second.connections))

    def test_paired_hostaddr_and_port_lists(self):
        with Listener() as silent, Listener(reject=True) as target:
            self.assertRejected(self.connect([silent.port, target.port], 'first.invalid,second.invalid',
                                             PGHOSTADDR='127.0.0.1,127.0.0.1'))
            self.assertEqual(1, len(target.connections))

    def test_hostaddr_list_without_hostnames(self):
        with Listener() as silent, Listener(reject=True) as target:
            self.assertRejected(self.connect([silent.port, target.port], PGSQL_TEST_HOST='',
                                             PGHOSTADDR='127.0.0.1,127.0.0.1'))
            self.assertEqual(1, len(target.connections))

    def test_hosts_from_environment(self):
        with Listener() as silent, Listener(reject=True) as target:
            self.assertRejected(self.connect([silent.port, target.port], PGSQL_TEST_HOST='',
                                             PGHOST='127.0.0.1,127.0.0.1'))

    def test_hosts_from_service_definition(self):
        with Listener() as silent, Listener(reject=True) as target, tempfile.TemporaryDirectory() as directory:
            service = Path(directory) / 'pg_service.conf'
            service.write_text('[failover]\nhost=127.0.0.1,127.0.0.1\nport=%d,%d\n' %
                               (silent.port, target.port))
            self.assertRejected(self.connect([], PGSQL_TEST_HOST='', PGPORT='', PGSERVICE='failover',
                                             PGSERVICEFILE=str(service)))

    def test_normalized_ipv6_hostaddr(self):
        try:
            silent = Listener(host='::1')
        except OSError as exc:
            if exc.errno in (errno.EAFNOSUPPORT, errno.EADDRNOTAVAIL):
                self.skipTest('IPv6 loopback is disabled on this host')
            raise
        with silent, Listener(reject=True, host='::1') as target:
            self.assertRejected(self.connect([silent.port, target.port], 'first.invalid,second.invalid',
                                             PGHOSTADDR='0:0:0:0:0:0:0:1,::1'))

    def test_single_port_for_all_hosts(self):
        with socket.socket() as refused, Listener(reject=True) as target:
            # A refused address is followed by a reachable address on the same port.
            refused.bind(('127.0.0.2', target.port))
            self.assertRejected(self.connect([target.port], '127.0.0.2,127.0.0.1'))
            self.assertEqual(1, len(target.connections))

    def test_empty_port_uses_libpq_default(self):
        # Read the compiled-in default through libpq's public metadata, including custom builds.
        class Option(ctypes.Structure):
            _fields_ = [(key, ctypes.c_char_p) for key in
                        ('keyword', 'envvar', 'compiled', 'val', 'label', 'dispchar')] + \
                       [('dispsize', ctypes.c_int)]
        libpq = ctypes.CDLL(ctypes.util.find_library('pq'))
        libpq.PQconndefaults.restype = ctypes.POINTER(Option)
        libpq.PQconndefaults.argtypes = []
        libpq.PQconninfoFree.argtypes = [ctypes.POINTER(Option)]
        libpq.PQconninfoFree.restype = None
        options = libpq.PQconndefaults()
        self.assertTrue(options)
        try:
            index = 0
            while options[index].keyword != b'port':
                self.assertIsNotNone(options[index].keyword)
                index += 1
            port = int(options[index].compiled)
        finally:
            libpq.PQconninfoFree(options)
        try:
            silent = Listener(host='127.0.0.2', port=port)
        except OSError as exc:
            if exc.errno == errno.EADDRINUSE:
                self.skipTest('libpq default port is already occupied on 127.0.0.2')
            raise
        with silent, Listener(reject=True) as target:
            self.assertRejected(self.connect(['', target.port], '127.0.0.2,127.0.0.1'))
            self.assertEqual(1, len(silent.connections))
            self.assertEqual(1, len(target.connections))

    def test_empty_host_before_timeout_keeps_the_active_entry(self):
        with Listener() as silent, Listener(reject=True) as target:
            self.assertRejected(self.connect([silent.port, silent.port, target.port], ',127.0.0.1,127.0.0.1'))
            self.assertEqual(1, len(silent.connections))

    def test_invalid_list_lengths_are_rejected(self):
        with Listener() as silent:
            result = self.connect([silent.port], '127.0.0.1,127.0.0.1', PGHOSTADDR='127.0.0.1')
            self.assertEqual('DBI:PGSQL:ERROR', result.get('err'))
            self.assertTrue('could not match' in result.get('desc', ''), 'could not match')
            self.assertEqual(0, len(silent.connections))

    def databaseEndpoint(self):
        # Extract only the endpoint, keeping the credential-bearing connection string in the child environment.
        code = QORE_HEADER + 'hash<auto> c=parse_datasource(ENV.QORE_DB_CONNSTR_PGSQL);\n' \
               'printf("%s\\n",make_json({"host":c.host,"port":c.port ?? 5432}));\n%endif\n'
        result = subprocess.run(['qore', '-b', '--enable-debug', '-'], input=code, text=True,
                                capture_output=True, check=True, timeout=15)
        self.assertEqual(0, len(result.stderr), error_codes(result.stderr))
        if result.stdout.strip() == 'SKIP_JSON':
            self.skipTest('requires the external Qore json module')
        return json.loads(result.stdout)

    @unittest.skipUnless(os.environ.get('QORE_DB_CONNSTR_PGSQL'), 'requires a disposable PostgreSQL database')
    def test_real_database_query_and_reopen_after_timeout(self):
        endpoint = self.databaseEndpoint()
        with Listener() as silent:
            result = self.connect([silent.port, endpoint['port']], '127.0.0.1,' + endpoint['host'],
                                  PGSQL_TEST_TIMEOUT='5', PGSQL_TEST_REOPEN='1')
            self.assertExactResult({'answer': 42}, result)
            self.assertEqual(2, len(silent.connections))

    @unittest.skipUnless(os.environ.get('QORE_DB_CONNSTR_PGSQL'), 'requires a disposable PostgreSQL database')
    def test_quoted_connection_options_survive_failover(self):
        endpoint = self.databaseEndpoint()
        with Listener() as silent:
            name = "failover's \\ application"
            result = self.connect([silent.port, endpoint['port']], '127.0.0.1,' + endpoint['host'],
                                  PGSQL_TEST_TIMEOUT='5', PGAPPNAME=name, PGSQL_TEST_APPNAME='1')
            self.assertExactResult({'application_name': name}, result)

    @unittest.skipUnless(os.environ.get('QORE_DB_CONNSTR_PGSQL'), 'requires a disposable PostgreSQL database')
    def test_prefer_standby_falls_back_to_primary_after_timeout(self):
        endpoint = self.databaseEndpoint()
        with Listener() as silent:
            result = self.connect([silent.port, endpoint['port']], '127.0.0.1,' + endpoint['host'],
                                  PGSQL_TEST_TIMEOUT='5', PGTARGETSESSIONATTRS='prefer-standby')
            self.assertExactResult({'answer': 42}, result)

    @unittest.skipUnless(os.environ.get('QORE_DB_CONNSTR_PGSQL'), 'requires a disposable PostgreSQL database')
    def test_target_session_attributes_survive_failover(self):
        endpoint = self.databaseEndpoint()
        with Listener() as silent:
            result = self.connect([silent.port, endpoint['port']], '127.0.0.1,' + endpoint['host'],
                                  PGSQL_TEST_TIMEOUT='5', PGTARGETSESSIONATTRS='read-only')
            self.assertEqual('DBI:PGSQL:ERROR', result.get('err'), masked_result(result))
            self.assertTrue('session is not read-only' in result.get('desc', ''), masked_result(result))


    def runStandbyProbe(self, proxy, in_transaction=False):
        env = os.environ.copy()
        env.update(PGSQL_TEST_PROXY_PORT=str(proxy.port), PGSSLMODE='disable')
        if in_transaction:
            env['PGSQL_TEST_IN_TRANSACTION'] = '1'
        else:
            env.pop('PGSQL_TEST_IN_TRANSACTION', None)
        command = shlex.split(env.get('QORE_TEST_COMMAND', 'qore'))
        completed = subprocess.run(command + ['-b', '--enable-debug', '-l', 'pgsql', '-'],
                                   input=STANDBY_QORE, text=True, env=env, capture_output=True, timeout=90)
        self.assertEqual(0, completed.returncode, error_codes(completed.stderr))
        self.assertEqual(0, len(completed.stderr), error_codes(completed.stderr))
        if completed.stdout.strip() == 'SKIP_JSON':
            self.skipTest('requires the external Qore json module')
        results = [line.removeprefix('STANDBY_RESULT ') for line in completed.stdout.splitlines()
                   if line.startswith('STANDBY_RESULT ')]
        self.assertEqual(1, len(results), error_codes(completed.stdout))
        return json.loads(results[0])

    @unittest.skipUnless(os.environ.get('QORE_DB_CONNSTR_PGSQL'), 'requires a disposable PostgreSQL database')
    def test_standby_read_only_error_reconnects(self):
        # a session that reached a demoted primary, now a hot standby, kept failing every write for as long as it
        # lived; the write refused by a standby resets the connection, and the next statement runs on a new one
        with StandbyProxy(self.databaseEndpoint()) as proxy:
            result = self.runStandbyProbe(proxy)
            self.assertEqual([{'err': 'DBI:PGSQL:ERROR', 'alterr': '25006'}], result.get('errors'), result)
            self.assertEqual(2, proxy.connections, 'the refused write opened a new connection')
            self.assertNotEqual(result['before'], result['after'], 'the old session is not reused')
            self.assertEqual('off', result['read_only'], 'the next statement runs in a new session')

    @unittest.skipUnless(os.environ.get('QORE_DB_CONNSTR_PGSQL'), 'requires a disposable PostgreSQL database')
    def test_standby_read_only_error_in_transaction_reports_the_lost_transaction(self):
        with StandbyProxy(self.databaseEndpoint()) as proxy:
            result = self.runStandbyProbe(proxy, True)
            self.assertEqual([{'err': 'DBI:PGSQL:ERROR', 'alterr': '25006'},
                              {'err': 'DBI:PGSQL:CONNECTION-ERROR', 'alterr': '25006'}], result.get('errors'), result)
            self.assertEqual(2, proxy.connections)
            self.assertNotEqual(result['before'], result['after'])

    @unittest.skipUnless(os.environ.get('QORE_DB_CONNSTR_PGSQL'), 'requires a disposable PostgreSQL database')
    def test_read_only_session_on_a_primary_keeps_its_connection(self):
        # the read-only transaction a session asked for on a primary is its own: the connection is kept
        with StandbyProxy(self.databaseEndpoint(), inject=False) as proxy:
            result = self.runStandbyProbe(proxy)
            self.assertEqual([{'err': 'DBI:PGSQL:ERROR', 'alterr': '25006'}], result.get('errors'), result)
            self.assertEqual(1, proxy.connections)
            self.assertEqual(result['before'], result['after'])
            self.assertEqual('on', result['read_only'])


if __name__ == '__main__':
    unittest.main()
