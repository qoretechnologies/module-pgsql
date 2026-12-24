#!/usr/bin/env python3
# Copyright 2026 Qore Technologies, s.r.o.
"""Check what a caller learns when the connection is lost, or the wait ends, at an exact point of a commit.

A proxy between the driver and a real PostgreSQL server cuts a connection before the server gets a statement, or after
the server has executed it and before the driver gets the answer. The exception's argument must have the key
commit_outcome_unknown exactly when the server may have committed (qore issue 9575).

QORE_MODULE_DIR selects the module under test, QORE_TEST_COMMAND can prefix qore with Valgrind, and
QORE_DB_CONNSTR_PGSQL gives a disposable database.
"""
import json
import os
import re
import shlex
import struct
import subprocess
import threading
import unittest

from test_connect_failover import QORE_HEADER, StandbyProxy, error_codes

KEY = 'commit_outcome_unknown'

PROBE = QORE_HEADER + r'''%requires pgsql
hash<auto> test = parse_json(ENV.PGSQL_TEST_CASE);
hash<auto> direct = parse_datasource(ENV.QORE_DB_CONNSTR_PGSQL);
hash<auto> config = direct + {
    "host": "127.0.0.1",
    "port": ENV.PGSQL_TEST_PROXY_PORT.toInt(),
    "options": (direct.options ?? {}) + (test.options ?? {}),
};
string table = sprintf("commit_outcome_%d_%d", getpid(), rand() % 100000);
int key = getpid();
Datasource admin(direct);
admin.exec("create table " + table + " (id int not null unique deferrable initially deferred)");
admin.commit();
on_exit {
    admin.rollback();
    if (test.writer) {
        admin.execRaw("drop function if exists " + table + "_write()");
        admin.execRaw("drop table if exists " + table + "_out");
    }
    admin.exec("drop table " + table);
    admin.commit();
}

if (test.writer) {
    admin.execRaw("create function " + table + "_write() returns integer language sql as 'insert into "
        + table + " select coalesce(max(id), 0) + 1 from " + table + " returning id'");
    admin.commit();
}

hash<auto> sub report(hash<ExceptionInfo> ex) {
    list<hash<auto>> next();
    for (*hash<ExceptionInfo> e = ex.next; e; e = e.next) {
        push next, {"err": e.err, "arg": e.arg};
    }
    return {"err": ex.err, "desc": ex.desc, "arg": ex.arg, "next": next};
}

string insert = "insert into " + table + " values (%v)";
AbstractDatasource ds = test.cls == "DatasourcePool"
    ? new DatasourcePool(config + {"options": config.options + {"min": 1, "max": 1}})
    : new Datasource(config);

# top-level variables are local to their thread, so the function takes all that it needs
list<auto> sub run(hash<auto> test, AbstractDatasource ds, string insert, int key, *Queue locked,
        *Queue done) {
    if (test.autocommit) {
        cast<Datasource>(ds).setAutoCommit(True);
        if (test.begin) {
            # the datasource does not know of this transaction
            cast<Datasource>(ds).execRaw(test.begin);
            ds.exec(insert, 1);
        }
    } else if (!test.idle) {
        ds.beginTransaction();
        foreach int id in (test.rows ?? (1,)) {
            ds.exec(insert, id);
        }
        if (test.cancel) {
            # the server releases this lock when it has committed
            ds.selectRow("select 1 as a from pg_advisory_xact_lock(9575, %v)", key);
            locked.push(True);
        }
    }
    if (test.mode) {
        # the proxy acts on the statement after this one
        ds.selectRow("select 'arm:" + test.mode + "' as a");
    }
    list<auto> errors();
    foreach string action in (test.actions) {
        try {
            switch (action) {
                case "commit": ds.commit(); break;
                case "rollback": ds.rollback(); break;
                case "insert": ds.exec(insert, 2); break;
                case "insert 4": ds.exec(insert, 4); break;
                case "begin": ds.beginTransaction(); break;
                case "failing copy": ds.exec("copy " + table + " (id) from stdin", {"id": ("no number",)}); break;
                case "failing bulk load": cast<Datasource>(ds).bulkLoadBegin(table, ("no_column",)); break;
                case "bulk load with a failing end": {
                    Datasource bds = cast<Datasource>(ds);
                    bds.bulkLoadBegin(table, ("id",));
                    bds.bulkLoadRows({"id": ("no number",)});
                    bds.bulkLoadEnd(True);
                    break;
                }
                case "arm": ds.selectRow("select 'arm:" + test.late_mode + "' as a"); break;
                case "function": ds.selectRow("select " + table + "_write() as id"); break;
                case "select into": ds.selectRow("select " + table + "_write() as id into " + table + "_out"); break;
                case "select": ds.selectRow("select count(*) as a from " + table); break;
                case "insert with select": ds.selectRow("with x as (insert into " + table
                    + " values (2) returning id) select id from x"); break;
                case "SQLStatement insert, observer with a query": {
                    # the observer runs after the statement, before the datasource counts as in a transaction
                    Datasource ods = cast<Datasource>(ds);
                    int queries = 0;
                    ods.setMutationObserver(*hash<SqlMutationDecisionInfo> sub (hash<SqlMutationEventInfo> ev) {
                        if (ev.event == SQL_MUTATION_EVENT_POST_EXEC) {
                            ods.selectRow("select 1 as a");
                            ++queries;
                        }
                        return NOTHING;
                    }, SQL_MUTATION_MASK_ALL);
                    on_exit ods.clearMutationObserver();
                    SQLStatement stmt(ods);
                    stmt.prepare(insert);
                    stmt.exec(2);
                    stmt.close();
                    if (!queries) {
                        throw "NO-OBSERVER", "the observer was not called";
                    }
                    break;
                }
                case "copy stopped by an observer": {
                    Datasource ods = cast<Datasource>(ds);
                    ods.setMutationObserver(*hash<SqlMutationDecisionInfo> sub (hash<SqlMutationEventInfo> ev) {
                        if (ev.event == SQL_MUTATION_EVENT_STREAM_BEGIN) {
                            hash<string, int> arg = {"a": 1};
                            throw "OBSERVER", "stopped", arg;
                        }
                        return NOTHING;
                    }, SQL_MUTATION_MASK_ALL);
                    on_exit ods.clearMutationObserver();
                    SqlMutationDeclaration decl(ods, <SqlMutationInfo>{
                        "op_id": "copy-1",
                        "path_id": table + ".copy",
                        "op_code": 9,
                        "effect": SQL_MUTATION_EFFECT_MAY_GROW,
                        "max_growth_bytes": 1048576,
                    });
                    ds.exec("copy " + table + " (id) from stdin", {"id": (3, 4)});
                    break;
                }
                case "failing bind": ds.exec(insert, {"no_type": 1}); break;
                case "SQLStatement with a failing second bind": {
                    SQLStatement stmt(cast<Datasource>(ds));
                    on_exit stmt.close();
                    stmt.prepare(insert);
                    stmt.exec(2);
                    stmt.exec({"no_type": 1});
                    break;
                }
                case "SQLStatement insert": {
                    SQLStatement stmt(cast<Datasource>(ds));
                    stmt.prepare(insert);
                    stmt.exec(2);
                    stmt.close();
                    break;
                }
                case "SQLStatement": {
                    SQLStatement stmt(cast<Datasource>(ds));
                    stmt.prepare(insert);
                    stmt.exec(2);
                    ds.selectRow("select 'arm:" + test.late_mode + "' as a");
                    stmt.exec(3);
                    break;
                }
                case "SQLStatement with a query": {
                    SQLStatement stmt(cast<Datasource>(ds));
                    stmt.prepare("select 1 as a");
                    stmt.exec();
                    stmt.close();
                    break;
                }
                case "select in SQL transaction": {
                    ds.selectRow("begin");
                    ds.selectRow("select 'arm:" + test.late_mode + "' as a");
                    ds.selectRow("select 1 as a");
                    break;
                }
                case "SQLStatement, then exec": {
                    SQLStatement stmt(cast<Datasource>(ds));
                    stmt.prepare(insert);
                    stmt.exec(2);
                    stmt.close();
                    ds.selectRow("select 'arm:" + test.late_mode + "' as a");
                    ds.exec(insert, 3);
                    break;
                }
                case "copy": ds.exec("copy " + table + " (id) from stdin", {"id": (3, 4)}); break;
                case "bulk load": {
                    Datasource bds = cast<Datasource>(ds);
                    bds.bulkLoadBegin(table, ("id",));
                    bds.bulkLoadRows({"id": (5, 6)});
                    bds.bulkLoadEnd(True);
                    break;
                }
                default: cast<Datasource>(ds).execRaw(action); break;
            }
            push errors, NOTHING;
        } catch (hash<ExceptionInfo> ex) {
            if (done) {
                # a cancelled thread is cancelled again in its next loop
                done.push(ex);
                return errors;
            }
            push errors, report(ex);
        }
    }
    return errors;
}

hash<auto> result;
if (test.cancel) {
    Queue locked();
    Queue done();
    int tid = background run(test, ds, insert, key, locked, done);
    locked.get(60s);
    # returns when the server has committed the transaction
    admin.selectRow("select 1 as a from pg_advisory_xact_lock(9575, %v)", key);
    admin.rollback();
    cancel_thread(tid, "cancelled while the commit waits for its answer");
    result.errors = (report(done.get(60s)),);
} else {
    result.errors = run(test, ds, insert, key);
}
result.rows = admin.select("select id from " + table + " order by id").id ?? ();
admin.rollback();
printf("OUTCOME_RESULT %s\n", make_json(result));
%endif
'''


class CutProxy(StandbyProxy):
    """Relay connections to the real server and act on the statement that follows "select 'arm:<mode>'".

    drop    the statement is not forwarded; the connection is cut
    answer  the server executes the statement; its answer is dropped and the connection is cut
    down    as "answer", and later connections are closed at once, as if the server were gone
    fatal   the server executes the statement; the client gets a FATAL error with SQLSTATE 57P01 in place of the answer
    hold    the server executes the statement; its answer is dropped and the connection stays open
    copy    as "answer" for the end of the next COPY, which is not a statement of its own
    copyfatal
            as "copy", but the client gets a FATAL error with SQLSTATE 57P01 in place of the answer
    blip    as "answer"; the next connection is closed at once, and on the one after it the first insert is lost as with
            "answer"
    """

    def __init__(self, endpoint):
        super().__init__(endpoint, inject=False)
        self.lock = threading.Lock()
        self.modes = {}
        self.acted = []
        self.down = False
        self.refuse = 0
        self.lose_insert = False

    @staticmethod
    def cut(*conns):
        for conn in conns:
            try:
                conn.shutdown(2)
            except OSError:
                pass

    def message(self, conn):
        head = self.receive(conn, 5)
        return head[:1], head + self.receive(conn, struct.unpack('!I', head[1:])[0] - 4)

    def toServer(self, client, server):
        try:
            if self.down:
                return
            if self.refuse:
                self.refuse -= 1
                return
            while True:
                size, = struct.unpack('!I', self.receive(client, 4))
                packet = self.receive(client, size - 4)
                if size == 8 and packet in (struct.pack('!I', 80877103), struct.pack('!I', 80877104)):
                    client.sendall(b'N')
                    continue
                server.sendall(struct.pack('!I', size) + packet)
                break
            armed = None
            while True:
                kind, data = self.message(client)
                if self.lose_insert and kind == b'P' and b'insert into commit_outcome' in data:
                    self.lose_insert = False
                    armed = 'answer'
                if armed in ('copy', 'copyfatal'):
                    if kind == b'c':
                        self.acted.append(armed)
                        with self.lock:
                            self.modes[client] = armed
                        armed = None
                elif kind == b'P':
                    if armed:
                        self.acted.append(armed)
                        if armed == 'drop':
                            return
                        with self.lock:
                            self.modes[client] = armed
                        armed = None
                    found = re.search(rb"select 'arm:(\w+)'", data)
                    if found:
                        armed = found.group(1).decode()
                server.sendall(data)
        except (OSError, EOFError):
            pass
        finally:
            self.cut(client, server)

    def toClient(self, server, client, inject):
        try:
            while True:
                kind, data = self.message(server)
                with self.lock:
                    mode = self.modes.get(client)
                if not mode:
                    client.sendall(data)
                    continue
                if kind != b'Z':
                    continue
                # the server has executed the statement and is idle
                if mode == 'hold':
                    with self.lock:
                        del self.modes[client]
                    continue
                if mode == 'down':
                    self.down = True
                if mode == 'blip':
                    self.refuse = 1
                    self.lose_insert = True
                if mode in ('fatal', 'copyfatal'):
                    body = b'SFATAL\0VFATAL\0C57P01\0Mterminating connection due to administrator command\0\0'
                    client.sendall(b'E' + struct.pack('!I', len(body) + 4) + body)
                return
        except (OSError, EOFError):
            pass
        finally:
            self.cut(client, server)


@unittest.skipUnless(os.environ.get('QORE_DB_CONNSTR_PGSQL'), 'requires a disposable PostgreSQL database')
class CommitOutcomeTest(unittest.TestCase):
    maxDiff = None

    def probe(self, **case):
        env = os.environ.copy()
        code = QORE_HEADER + 'hash<auto> c=parse_datasource(ENV.QORE_DB_CONNSTR_PGSQL);\n' \
            'printf("%s\\n",make_json({"host":c.host,"port":c.port ?? 5432}));\n%endif\n'
        endpoint = subprocess.run(['qore', '-b', '--enable-debug', '-'], input=code, text=True, env=env,
                                  capture_output=True, check=True, timeout=30)
        if endpoint.stdout.strip() == 'SKIP_JSON':
            self.skipTest('requires the external Qore json module')
        with CutProxy(json.loads(endpoint.stdout)) as proxy:
            env.update(PGSQL_TEST_PROXY_PORT=str(proxy.port), PGSSLMODE='disable', PGGSSENCMODE='disable',
                       PGSQL_TEST_CASE=json.dumps(case))
            completed = subprocess.run(shlex.split(env.get('QORE_TEST_COMMAND', 'qore'))
                                       + ['-b', '--enable-debug', '-l', 'pgsql', '-'],
                                       input=PROBE, text=True, env=env, capture_output=True, timeout=180)
            self.assertEqual(0, completed.returncode, error_codes(completed.stderr))
            self.assertEqual(0, len(completed.stderr), error_codes(completed.stderr))
            mode = case.get('mode') or case.get('late_mode')
            expected = ['blip', 'answer'] if mode == 'blip' else [mode] if mode else []
            self.assertEqual(expected, proxy.acted, 'the proxy acted as planned')
        results = [line.removeprefix('OUTCOME_RESULT ') for line in completed.stdout.splitlines()
                   if line.startswith('OUTCOME_RESULT ')]
        self.assertEqual(1, len(results), error_codes(completed.stdout))
        return json.loads(results[0])

    def assertUnknown(self, error, err='DBI:PGSQL:CONNECTION-ERROR'):
        self.assertIsNotNone(error, 'the caller gets an error')
        self.assertEqual(err, error['err'])
        for ex in [error] + error['next']:
            self.assertIs(True, (ex['arg'] or {}).get(KEY), ex['err'] + ': the outcome is marked as unknown')

    def assertNotCommitted(self, error, err='DBI:PGSQL:CONNECTION-ERROR'):
        self.assertIsNotNone(error, 'the caller gets an error')
        self.assertEqual(err, error['err'])
        for ex in [error] + error['next']:
            self.assertNotIn(KEY, ex['arg'] or {}, ex['err'] + ': nothing was committed')

    def test_commit_lost_before_the_server_gets_it(self):
        for cls in 'Datasource', 'DatasourcePool':
            with self.subTest(cls):
                result = self.probe(cls=cls, mode='drop', actions=['commit', 'rollback'])
                self.assertUnknown(result['errors'][0])
                self.assertIn('outcome is unknown', result['errors'][0]['desc'])
                self.assertEqual('', result['errors'][0]['arg']['alterr'], 'the other keys are kept')
                self.assertEqual(['DBI:PGSQL:ERROR'], [ex['err'] for ex in result['errors'][0]['next']],
                                 'the exceptions after it are kept')
                self.assertIsNone(result['errors'][1], 'the lost commit has ended the transaction')
                self.assertEqual([], result['rows'])

    def test_commit_lost_after_the_server_committed(self):
        for cls in 'Datasource', 'DatasourcePool':
            with self.subTest(cls):
                result = self.probe(cls=cls, mode='answer', actions=['commit'])
                self.assertUnknown(result['errors'][0])
                self.assertEqual([1], result['rows'], 'the server has committed')

    def test_session_ended_by_the_administrator_during_the_commit(self):
        result = self.probe(mode='fatal', actions=['commit'])
        self.assertUnknown(result['errors'][0])
        self.assertEqual([1], result['rows'])

    def test_commit_sent_as_sql(self):
        for sql in 'commit', '/* done */ END', '; -- end\n;commit', 'commit and chain':
            with self.subTest(sql):
                result = self.probe(mode='answer' if sql != 'commit and chain' else 'drop', actions=[sql, 'rollback'])
                self.assertUnknown(result['errors'][0])
                self.assertIsNone(result['errors'][1])

    def test_two_phase_commit(self):
        result = self.probe(mode='drop', actions=["prepare transaction 'qore-9575'", 'insert', 'rollback'])
        self.assertUnknown(result['errors'][0])
        self.assertIn('whether the transaction was prepared', result['errors'][0]['desc'])
        self.assertUnknown(result['errors'][1])
        self.assertIsNone(result['errors'][2])
        self.assertEqual([], result['rows'])
        result = self.probe(mode='drop', autocommit=True, actions=["commit prepared 'qore-9575'"])
        self.assertUnknown(result['errors'][0])

    def test_wait_for_the_commit_ended_by_a_timeout(self):
        result = self.probe(mode='hold', options={'query-timeout': 2000}, actions=['commit'])
        self.assertUnknown(result['errors'][0], 'DBI:PGSQL:QUERY-TIMEOUT')
        self.assertIn('2000 milliseconds', result['errors'][0]['desc'])
        self.assertEqual([1], result['rows'])

    def test_wait_for_the_commit_ended_by_a_cancellation(self):
        result = self.probe(mode='hold', cancel=True, actions=['commit'])
        self.assertUnknown(result['errors'][0], 'THREAD-CANCELLED')
        self.assertIn('cancelled while the commit waits', result['errors'][0]['desc'])
        self.assertEqual([1], result['rows'], 'the server has committed')

    def test_statement_in_autocommit_mode(self):
        result = self.probe(mode='down', autocommit=True, actions=['insert', 'insert'])
        self.assertUnknown(result['errors'][0])
        self.assertNotCommitted(result['errors'][1])  # there is no connection on which it could have been sent
        self.assertEqual([2], result['rows'], 'the server has committed the statement')

    def test_statement_while_the_server_has_no_transaction(self):
        # outside autocommit mode, the core sends no BEGIN for a select method, so the server commits this on its own
        for cls in 'Datasource', 'DatasourcePool':
            with self.subTest(cls):
                result = self.probe(cls=cls, mode='down', idle=True, actions=['insert with select'])
                self.assertUnknown(result['errors'][0])
                self.assertEqual([2], result['rows'], 'the server has committed the statement')

    def test_statement_committed_before_the_connection_is_lost(self):
        # whether an SQLStatement starts a transaction depends on the Qore version; if it does not, its row is committed
        # and a caller that repeats the work after the loss would insert it again
        for actions in (['SQLStatement'], ['SQLStatement, then exec'], ['SQLStatement, then exec', 'insert'],
                        ['SQLStatement, then exec', 'commit']):
            for mode in 'answer', 'drop':
                with self.subTest(actions=actions, mode=mode):
                    result = self.probe(late_mode=mode, idle=True, actions=actions + ['rollback'])
                    self.assertIsNone(result['errors'][-1])
                    for error in result['errors'][:-1]:
                        (self.assertUnknown if result['rows'] else self.assertNotCommitted)(error)

    def test_statement_lost_on_the_connection_after_a_failed_reset(self):
        # the state of the server is unknown when the statement starts, as the connection is known to be lost
        result = self.probe(mode='blip', autocommit=True, actions=['insert', 'insert 4'])
        self.assertUnknown(result['errors'][0])
        # the loss of the second attempt has the code of any other error
        self.assertUnknown(result['errors'][1], 'DBI:PGSQL:ERROR')
        self.assertEqual([2, 4], result['rows'], 'the server has committed both statements')

    def test_other_errors_after_a_committed_statement(self):
        # If the Qore version starts no transaction for an SQLStatement, the datasource counts as in a transaction after
        # it while the server has none, so the server commits what follows at once.  The row then stays, whatever error
        # ends the work
        for first in (['SQLStatement insert'], ['SQLStatement insert, observer with a query'],
                      ['SQLStatement with a query', 'copy'],
                      ['SQLStatement with a query', 'insert with select'],
                      ['SQLStatement with a query', 'bulk load']):
            for late_mode, last, err in ((None, ['select 1/0 as a'], 'DBI:PGSQL:ERROR'),
                                         (None, ['failing copy'], 'DBI:PGSQL:ERROR'),
                                         (None, ['failing bulk load'], 'DBI:PGSQL:ERROR'),
                                         (None, ['bulk load with a failing end'], 'DBI:PGSQL:ERROR'),
                                         (None, ['failing bind'], 'DBI:PGSQL:BIND-ERROR'),
                                         (None, ['copy stopped by an observer'], 'OBSERVER'),
                                         ('drop', ['arm', 'insert'], 'DBI:PGSQL:CONNECTION-ERROR')):
                with self.subTest(first=first, last=last):
                    result = self.probe(late_mode=late_mode, idle=True, actions=first + last + ['rollback'])
                    self.assertEqual([None] * (len(result['errors']) - 2), result['errors'][:-2])
                    (self.assertUnknown if result['rows'] else self.assertNotCommitted)(result['errors'][-2], err)
                    self.assertIsNone(result['errors'][-1])
        # the statement is lost before the server gets it, and succeeds when it is sent again on a new connection
        self.assertEqual({'errors': [None, None], 'rows': [2]},
                         self.probe(mode='drop', idle=True, actions=['SQLStatement insert', 'commit']))
        result = self.probe(mode='drop', idle=True, actions=['SQLStatement insert', 'select 1/0 as a', 'rollback'])
        self.assertIsNone(result['errors'][0])
        (self.assertUnknown if result['rows'] else self.assertNotCommitted)(result['errors'][1], 'DBI:PGSQL:ERROR')
        result = self.probe(idle=True, actions=['SQLStatement with a failing second bind', 'rollback'])
        (self.assertUnknown if result['rows'] else self.assertNotCommitted)(result['errors'][0], 'DBI:PGSQL:BIND-ERROR')

    def test_committed_statement_does_not_mark_work_outside_a_transaction(self):
        # a pooled connection can have another user by then
        for cls in 'Datasource', 'DatasourcePool':
            with self.subTest(cls):
                result = self.probe(cls=cls, late_mode='down', idle=True,
                                    actions=['insert with select', 'arm', 'select'])
                self.assertEqual([None] * 2, result['errors'][:2])
                self.assertNotCommitted(result['errors'][2])
                self.assertEqual([2], result['rows'])

        # an SQLStatement can start the datasource's transaction without the driver being told
        result = self.probe(idle=True, actions=['insert with select', 'SQLStatement with a query', 'select 1/0 as a',
                                                'rollback'])
        self.assertNotCommitted(result['errors'][2], 'DBI:PGSQL:ERROR')
        self.assertEqual([2], result['rows'])

    def test_errors_after_a_commit_sent_as_sql(self):
        # the datasource still counts as in a transaction
        result = self.probe(actions=['commit;', 'select 1/0 as a', 'rollback'])
        self.assertUnknown(result['errors'][1], 'DBI:PGSQL:ERROR')
        self.assertEqual([1], result['rows'])
        # the server answers the COMMIT of a failed transaction with ROLLBACK: an error, and the outcome is known
        result = self.probe(actions=['select 1/0 as a', 'commit;', 'select 1/0 as a', 'rollback'])
        self.assertNotCommitted(result['errors'][1], 'DBI:PGSQL:COMMIT-ERROR')
        self.assertNotCommitted(result['errors'][2], 'DBI:PGSQL:ERROR')
        self.assertEqual([], result['rows'])

    def test_loss_of_a_transaction_that_is_none_of_the_datasource(self):
        for cls in 'Datasource', 'DatasourcePool':
            with self.subTest(cls):
                result = self.probe(cls=cls, late_mode='drop', idle=True,
                                    actions=['select in SQL transaction', 'begin', 'insert', 'commit'])
                self.assertNotCommitted(result['errors'][0])
                self.assertEqual([None] * 3, result['errors'][1:], 'the datasource can be used again')
                self.assertEqual([2], result['rows'])

    def test_marks_end_with_the_transaction(self):
        # the loss of the second transaction is not marked for the statement that was committed before the first ended
        for end in 'commit', 'rollback':
            with self.subTest(end):
                result = self.probe(late_mode='drop', idle=True, actions=['insert with select', end, 'begin', 'insert',
                                                                         'arm', 'insert', 'rollback'])
                self.assertEqual([None] * 5, result['errors'][:5])
                self.assertNotCommitted(result['errors'][5])
                self.assertIsNone(result['errors'][6])

    def test_commit_after_a_comment_ended_by_a_carriage_return(self):
        result = self.probe(mode='answer', actions=['-- end\rcommit', 'rollback'])
        self.assertUnknown(result['errors'][0])
        self.assertIsNone(result['errors'][1])
        self.assertIn('outcome is unknown', result['errors'][0]['desc'])
        self.assertEqual([1], result['rows'])

    def test_query_with_side_effects(self):
        # A plain query is retried outside a transaction. The function can write twice, or the retry
        # can fail because the first SELECT INTO already made the table. Use a transaction for both.
        result = self.probe(mode='answer', idle=True, writer=True, actions=['function'])
        self.assertEqual({'errors': [None], 'rows': [1, 2]}, result)
        result = self.probe(mode='answer', idle=True, writer=True, actions=['select into'])
        self.assertNotCommitted(result['errors'][0], 'DBI:PGSQL:ERROR')
        self.assertEqual([1], result['rows'])
        for action in ('function', 'select into'):
            with self.subTest(action=action):
                result = self.probe(mode='answer', writer=True, actions=[action, 'rollback'])
                self.assertNotCommitted(result['errors'][0])
                self.assertIsNone(result['errors'][1])
                self.assertEqual([], result['rows'])

    def test_plain_query_in_autocommit_mode(self):
        # it can write through a function
        result = self.probe(mode='down', autocommit=True, actions=['select'])
        self.assertUnknown(result['errors'][0])

    def test_copy_in_autocommit_mode(self):
        for mode in ('copy', 'copyfatal'):
            for action, rows in (('copy', [3, 4]), ('bulk load', [5, 6])):
                with self.subTest(f'{action}, {mode}'):
                    result = self.probe(mode=mode, autocommit=True, actions=[action])
                    self.assertUnknown(result['errors'][0], 'DBI:PGSQL:COPY-ERROR')
                    if mode == 'copyfatal':
                        self.assertIn('terminating connection', result['errors'][0]['desc'], 'the client got the error')
                    self.assertEqual(rows, result['rows'], 'the server has committed the COPY')
                    # in a transaction, the loss of the COPY's end commits nothing
                    result = self.probe(mode=mode, actions=[action, 'rollback'])
                    self.assertNotCommitted(result['errors'][0], 'DBI:PGSQL:COPY-ERROR')
                    self.assertEqual([], result['rows'])

    def test_no_mark_when_nothing_was_committed(self):
        # Qore 3.0 builds have both behaviours. Probe a deferred constraint failure on a healthy connection:
        # since qore#9799 a second commit with no intervening work must report the failed commit.
        refused = self.probe(rows=[1, 1], actions=['commit', 'commit'])
        self.assertNotCommitted(refused['errors'][0], 'DBI:PGSQL:ERROR')
        self.assertEqual('23505', refused['errors'][0]['arg']['alterr'])
        self.assertEqual([], refused['rows'])
        reports_failed_commit = refused['errors'][1] is not None
        if reports_failed_commit:
            self.assertNotCommitted(refused['errors'][1], 'DATASOURCE-COMMIT-ERROR')

        with self.subTest('lost at a statement; later calls raise until the transaction is ended'):
            result = self.probe(mode='drop', actions=['insert', 'insert', 'commit', 'commit'])
            for error in result['errors'][:3]:
                self.assertNotCommitted(error)
            if reports_failed_commit:
                self.assertNotCommitted(result['errors'][3], 'DATASOURCE-COMMIT-ERROR')
            else:
                self.assertIsNone(result['errors'][3])
            self.assertEqual([], result['rows'])
        with self.subTest('a transaction cannot be started, or a plain query is lost, as the server is gone'):
            for cls in 'Datasource', 'DatasourcePool':
                for action in 'begin', 'select':
                    result = self.probe(cls=cls, mode='down', idle=True, actions=[action])
                    self.assertNotCommitted(result['errors'][0])
                    self.assertEqual([], result['rows'])
        with self.subTest('lost at a statement of a transaction started with SQL in autocommit mode'):
            for sql in 'begin', 'start transaction':
                result = self.probe(mode='drop', autocommit=True, begin=sql, actions=['insert', 'insert', 'ROLLBACK'])
                self.assertNotCommitted(result['errors'][0])
                self.assertNotCommitted(result['errors'][1])
                self.assertIsNone(result['errors'][2])
                self.assertEqual([], result['rows'])
        with self.subTest('lost at a rollback'):
            result = self.probe(mode='answer', actions=['rollback'])
            self.assertNotCommitted(result['errors'][0])
            self.assertEqual([], result['rows'])
        with self.subTest('lost at a savepoint'):
            self.assertNotCommitted(self.probe(mode='answer', actions=['savepoint a', 'rollback'])['errors'][0])
        with self.subTest('the server refuses a statement in autocommit mode'):
            result = self.probe(autocommit=True, actions=['select 1/0'])
            self.assertNotCommitted(result['errors'][0], 'DBI:PGSQL:ERROR')
        with self.subTest('timeout of a statement in a transaction'):
            result = self.probe(options={'query-timeout': 500}, actions=['select pg_sleep(60)', 'rollback'])
            self.assertNotCommitted(result['errors'][0], 'DBI:PGSQL:QUERY-TIMEOUT')

    def test_no_error_without_a_loss(self):
        for cls in 'Datasource', 'DatasourcePool':
            with self.subTest(cls):
                self.assertEqual({'errors': [None], 'rows': [1]}, self.probe(cls=cls, actions=['commit']))


if __name__ == '__main__':
    unittest.main()
