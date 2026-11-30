import io
import json
import lzma
import os
import re
import sqlite3
import subprocess
import sys
import tarfile
import tempfile
import unittest
import urllib.error
import urllib.request
from unittest import mock

import dict_updater
import ocr_server
import psk_store


class TestDictUpdaterSecurity(unittest.TestCase):
    def test_https_only_redirect_handler_blocks_downgrade(self) -> None:
        handler = dict_updater._HTTPSOnlyRedirectHandler()
        req = urllib.request.Request("https://example.com/file.tar.gz")
        with self.assertRaises(ValueError):
            handler.redirect_request(
                req,
                io.BytesIO(b""),
                302,
                "Found",
                {},
                "http://evil.example.com/file.tar.gz",
            )

    def test_pinned_dict_sources_have_https_and_sha256(self) -> None:
        for asset_id in ("kanji_stroke_font", "kangxi_radicals"):
            self.assertIn(asset_id, dict_updater.PINNED_DICT_SOURCES)
            url, sha256, ver = dict_updater.PINNED_DICT_SOURCES[asset_id]
            self.assertTrue(url.startswith("https://"), f"{asset_id} URL must be HTTPS")
            self.assertRegex(sha256, r"^[0-9a-f]{64}$", f"{asset_id} SHA-256 must be 64 hex chars")
            self.assertTrue(ver)

    def test_extract_single_tar_member_enforces_max_bytes_plain(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tar_path = os.path.join(td, "plain.tar")
            dest_path = os.path.join(td, "out.bin")
            payload = b"A" * 4096
            with tarfile.open(tar_path, "w") as tf:
                info = tarfile.TarInfo("payload.bin")
                info.size = len(payload)
                tf.addfile(info, io.BytesIO(payload))

            with self.assertRaises(RuntimeError):
                dict_updater._extract_single_tar_member(
                    tar_path,
                    predicate=lambda n: n == "payload.bin",
                    dest_path=dest_path,
                    max_bytes=1024,
                )
            self.assertFalse(os.path.exists(dest_path))

    def test_extract_single_tar_member_enforces_max_bytes_xz_bomb(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tar_path = os.path.join(td, "bomb.tar")
            dest_path = os.path.join(td, "out.bin")
            compressed = lzma.compress(b"\x00" * (2 * 1024 * 1024))
            with tarfile.open(tar_path, "w") as tf:
                info = tarfile.TarInfo("jamdict.db.xz")
                info.size = len(compressed)
                tf.addfile(info, io.BytesIO(compressed))

            with self.assertRaises(RuntimeError):
                dict_updater._extract_single_tar_member(
                    tar_path,
                    predicate=lambda n: n == "jamdict.db.xz",
                    dest_path=dest_path,
                    max_bytes=64 * 1024,
                )
            self.assertFalse(os.path.exists(dest_path))


class TestOcrServerSecurity(unittest.TestCase):
    def test_no_pickle_imported_in_ocr_server(self) -> None:
        self.assertFalse(hasattr(ocr_server, "pickle"))

    def test_yomitan_terms_cache_uses_json_and_ignores_pkl(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            dict_dir = os.path.join(td, "dictionaries")
            cache_dir = os.path.join(dict_dir, ".cache")
            os.makedirs(cache_dir, exist_ok=True)
            db_path = os.path.join(cache_dir, "sample.db")
            terms_json = os.path.join(cache_dir, "sample.terms.json")
            legacy_pkl = os.path.join(cache_dir, "sample.terms.pkl")

            conn = sqlite3.connect(db_path)
            conn.execute("CREATE TABLE entries (id INTEGER PRIMARY KEY, term TEXT, reading TEXT, headword TEXT, pos TEXT, glosses TEXT, score INTEGER, dict_title TEXT)")
            conn.execute("CREATE TABLE search_index (lookup_key TEXT, entry_id INTEGER)")
            conn.execute("INSERT INTO entries VALUES (1, '猫', 'ねこ', '猫', 'n', '[\"cat\"]', 0, 'Sample')")
            conn.execute("INSERT INTO search_index VALUES ('猫', 1)")
            conn.execute("INSERT INTO search_index VALUES ('ねこ', 1)")
            conn.commit()
            conn.close()

            # Write invalid pickle bytes that would fail/execute if ever loaded, plus malformed JSON
            with open(legacy_pkl, "wb") as f:
                f.write(b"cos\nsystem\n(S'echo pwned'\ntR.")
            with open(terms_json, "w", encoding="utf-8") as f:
                f.write("{bad json")

            mgr = ocr_server.YomitanDictionaryManager.__new__(ocr_server.YomitanDictionaryManager)
            mgr.cache_dir = cache_dir
            mgr._db_conns = []
            mgr.known_terms = set()
            mgr.loaded_dicts = []
            try:
                ok = mgr._open_cached_db(db_path, terms_json, "Sample", 1)
                self.assertTrue(ok)
                self.assertEqual(mgr.known_terms, {"猫", "ねこ"})
                with open(terms_json, "r", encoding="utf-8") as f:
                    rebuilt = json.load(f)
                self.assertEqual(set(rebuilt), {"猫", "ねこ"})
            finally:
                for c in mgr._db_conns:
                    c.close()

    def test_private_ip_rate_limiting_and_loopback_exemption(self) -> None:
        with ocr_server._auth_lock:
            ocr_server._auth_failures.clear()

        try:
            # Loopback is exempt
            for _ in range(15):
                ocr_server._record_auth_result("127.0.0.1", False)
            self.assertFalse(ocr_server._is_ip_banned("127.0.0.1"))

            # Private IP allowed up to 9 failures, banned on 10th
            priv_ip = "192.168.1.50"
            for _ in range(9):
                ocr_server._record_auth_result(priv_ip, False)
            self.assertFalse(ocr_server._is_ip_banned(priv_ip))
            ocr_server._record_auth_result(priv_ip, False)
            self.assertTrue(ocr_server._is_ip_banned(priv_ip))

            # Public IP banned on 3rd failure
            pub_ip = "8.8.8.8"
            for _ in range(2):
                ocr_server._record_auth_result(pub_ip, False)
            self.assertFalse(ocr_server._is_ip_banned(pub_ip))
            ocr_server._record_auth_result(pub_ip, False)
            self.assertTrue(ocr_server._is_ip_banned(pub_ip))
        finally:
            with ocr_server._auth_lock:
                ocr_server._auth_failures.clear()

    def test_upload_only_media_proxy_rejects_unauthenticated_post(self) -> None:
        with ocr_server._upload_only_media_proxy("https://sync.ankiweb.net/") as proxy_url:
            base_url = re.sub(r"^((?:http://[^/]+)).*$", r"\1", proxy_url)
            req = urllib.request.Request(base_url + "/msync/mediaChanges", data=b"{}", method="POST")
            with self.assertRaises(urllib.error.HTTPError) as ctx:
                urllib.request.urlopen(req, timeout=5)
            self.assertEqual(ctx.exception.code, 403)
            ctx.exception.close()

            bad_req = urllib.request.Request(base_url + "/wrongtoken/msync/mediaChanges", data=b"{}", method="POST")
            with self.assertRaises(urllib.error.HTTPError) as ctx2:
                urllib.request.urlopen(bad_req, timeout=5)
            self.assertEqual(ctx2.exception.code, 403)
            ctx2.exception.close()


class TestPskStorePermissions(unittest.TestCase):
    def test_apply_restricted_permissions_logs_warning_on_failure(self) -> None:
        with tempfile.NamedTemporaryFile(delete=False) as tf:
            path = tf.name
        try:
            if os.name == "nt":
                fake_res = subprocess.CompletedProcess(args=["icacls"], returncode=5, stdout="", stderr="Access is denied.")
                with mock.patch("psk_store.subprocess.run", return_value=fake_res), \
                     self.assertLogs("3ds_ocr_psk", level="WARNING") as cm:
                    ok = psk_store.apply_restricted_permissions(path)
                self.assertFalse(ok)
                self.assertTrue(any("icacls exit 5" in m for m in cm.output))
            else:
                with mock.patch("psk_store.os.chmod", side_effect=PermissionError("denied")), \
                     self.assertLogs("3ds_ocr_psk", level="WARNING") as cm:
                    ok = psk_store.apply_restricted_permissions(path)
                self.assertFalse(ok)
                self.assertTrue(any("Failed to restrict permissions" in m for m in cm.output))
        finally:
            try:
                os.remove(path)
            except OSError:
                pass


if __name__ == "__main__":
    unittest.main()
