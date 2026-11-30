import importlib.util
import os
from pathlib import Path
import sys
import tempfile
import types
import unittest
from unittest.mock import patch


MODULE = Path(__file__).resolve().parents[2] / "third_party/cpython/Lib/maios_wsgi.py"


class StaticCacheTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.old_cwd = os.getcwd()
        os.chdir(self.temp.name)
        spec = importlib.util.spec_from_file_location("maios_wsgi_test", MODULE)
        self.module = importlib.util.module_from_spec(spec)
        with patch.dict(sys.modules, {"webserver": types.ModuleType("webserver")}):
            spec.loader.exec_module(self.module)

    def tearDown(self):
        os.chdir(self.old_cwd)
        self.temp.cleanup()

    def asset(self, path, data):
        file = Path(".maios_django_static") / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_bytes(data)
        return file

    def test_admin_cached_and_reset(self):
        file = self.asset("admin/css/base.css", b"first")
        self.assertEqual(self.module._static_response("/static/admin/css/base.css", "GET")[2], b"first")
        file.write_bytes(b"second")
        self.assertEqual(self.module._static_response("/static/admin/css/base.css", "GET")[2], b"first")
        self.module._reset_static_cache()
        self.assertEqual(self.module._static_response("/static/admin/css/base.css", "GET")[2], b"second")

    def test_custom_asset_remains_live_and_head_has_length(self):
        file = self.asset("custom/style.css", b"abc")
        self.assertEqual(self.module._static_response("/static/custom/style.css", "GET")[2], b"abc")
        file.write_bytes(b"new!")
        status, headers, body = self.module._static_response("/static/custom/style.css", "HEAD")
        self.assertEqual((status, dict(headers)["Content-Length"], body), ("200 OK", "4", b""))

    def test_eviction_and_missing_files(self):
        self.module._STATIC_CACHE_LIMIT = 5
        self.asset("admin/a.css", b"123")
        self.asset("admin/b.css", b"456")
        self.module._static_response("/static/admin/a.css", "GET")
        self.module._static_response("/static/admin/b.css", "GET")
        self.assertEqual(len(self.module._STATIC_CACHE), 1)
        self.assertEqual(self.module._static_cache_bytes, 3)
        self.assertEqual(self.module._static_response("/static/admin/missing", "GET")[0], "404 Not Found")
        self.assertEqual(self.module._static_response("/static/../secret", "GET")[0], "404 Not Found")


if __name__ == "__main__":
    unittest.main()
