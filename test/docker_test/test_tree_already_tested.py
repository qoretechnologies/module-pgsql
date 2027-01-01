#!/usr/bin/env python3
# Copyright (C) 2026 Qore Technologies, s.r.o.
# SPDX-License-Identifier: MIT
"""The CI tokens are sent to the GitLab API only, not to the address of a redirect."""

from http.server import BaseHTTPRequestHandler, HTTPServer
import importlib.util
import json
from pathlib import Path
import sys
import threading
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
SPEC = importlib.util.spec_from_file_location("tree_already_tested", HERE / "tree-already-tested.py")
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)

EVIDENCE = {"id": 1}


class Server:
    """A loopback server that records the headers of each request."""
    def __init__(self, location=None):
        seen = self.seen = []

        class Handler(BaseHTTPRequestHandler):
            def do_GET(self):
                seen.append({name.lower(): value for name, value in self.headers.items()})
                body = b"" if location else json.dumps(EVIDENCE).encode()
                self.send_response(302 if location else 200)
                if location:
                    self.send_header("Location", location)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *args):
                pass

        self.httpd = HTTPServer(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self.httpd.server_port}"
        self.thread = threading.Thread(target=self.httpd.serve_forever)
        self.thread.start()

    def close(self):
        self.httpd.shutdown()
        self.thread.join()
        self.httpd.server_close()


class GitLabApiTest(unittest.TestCase):
    def check(self, variable, header):
        storage = Server()
        self.addCleanup(storage.close)
        gitlab = Server(storage.url + "/artifact")
        self.addCleanup(gitlab.close)
        api = MODULE.GitLabApi({"CI_API_V4_URL": gitlab.url, variable: "invented"})
        self.assertEqual(api.read("/file"), EVIDENCE)
        self.assertEqual([seen.get(header) for seen in gitlab.seen], ["invented"])
        self.assertEqual(len(storage.seen), 1)
        self.assertNotIn(header, storage.seen[0])

    def test_job_token(self):
        self.check("CI_JOB_TOKEN", "job-token")

    def test_private_token(self):
        self.check("QORE_CI_READ_API_TOKEN", "private-token")


if __name__ == "__main__":
    unittest.main()
