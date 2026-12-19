"""Synthetic session adapter compatibility tests; no browser/profile access."""
import json
import pathlib
import subprocess
import sys
import tempfile
import unittest

HARNESS = sys.argv.pop(1)


class SessionModel(unittest.TestCase):
    def run_model(self, cookies, rules=None, fetch=False):
        with tempfile.TemporaryDirectory() as root:
            root = pathlib.Path(root)
            records = root / "cookies.json"
            records.write_text(json.dumps(cookies))
            patterns = "-"
            if rules is not None:
                patterns = root / "rules.json"
                patterns.write_text(json.dumps(rules))
            result = subprocess.run([HARNESS, str(records), str(patterns),
                                     "fetch" if fetch else "all"],
                                    capture_output=True, text=True, check=True)
            return json.loads(result.stdout)

    @staticmethod
    def cookie(name, **fields):
        return dict(name=name, domain="example.test", path="/", context=None,
                    origin_attributes={}, partition=None, **fields)

    def test_roles_hints_and_fetch(self):
        names = ["sessionid", "csrftoken", "__Secure-AUTH_TOKEN", "refresh_token",
                 "id_token", "unknown", "SESSIONID"]
        result = self.run_model([self.cookie(n) for n in names], fetch=True)
        self.assertEqual(result["error"], 0)
        self.assertEqual([c["role"] for c in result["cookies"]],
                         ["session", "csrf", "access_token", "refresh_token",
                          "id_token", "unclassified", "session"])
        self.assertEqual(result["cookies"][0]["evidence"], "framework-default-name")
        self.assertEqual(result["cookies"][-1]["evidence"], "generic-name-only")
        self.assertEqual(result["cookies"][0]["rule_hints"][0]["id"], "django-default")
        self.assertEqual(result["bundles"][0]["unclassified"], [])
        self.assertEqual(len(result["bundles"][0]["authentication"]), 5)
        keys = list(result["cookies"][0])
        self.assertEqual(keys[-4:], ["role", "evidence", "rule_hints", "applicability"])

    def test_order_precedence_and_nullable_hint(self):
        rules = dict(schema_version=1, generic={"csrf": ["both"], "session": ["both"]},
                     frameworks=[dict(id="a", source="synthetic", names=["specific"],
                                      csrf_names=[], chunked=False, csrf_hint=None),
                                 dict(id="b", source="synthetic", names=[],
                                      csrf_names=["specific"], chunked=False, csrf_hint="X-CSRF")])
        result = self.run_model([self.cookie("both"), self.cookie("specific")], rules)
        a, b = result["cookies"]
        self.assertEqual(a["role"], "csrf")
        self.assertEqual(b["role"], "csrf")
        self.assertEqual([h["id"] for h in b["rule_hints"]], ["a", "b"])
        self.assertIsNone(b["rule_hints"][0]["csrf_header_hint"])
        rules["generic"] = {"session": ["both"], "csrf": ["both"]}
        self.assertEqual(self.run_model([self.cookie("both")], rules)["cookies"][0]["role"],
                         "session")

    def test_missing_null_and_structural_scope(self):
        cookies = [self.cookie("sessionid") for _ in range(7)]
        del cookies[0]["context"]
        del cookies[1]["context"]
        cookies[3]["origin_attributes"] = {"a": 1, "b": 2}
        cookies[4]["origin_attributes"] = {"b": 2, "a": 1}
        cookies[5]["partition"] = "separate"
        cookies[6]["context"] = "separate"
        result = self.run_model(cookies)
        self.assertEqual([len(b["authentication"]) for b in result["bundles"]], [2, 1, 2, 1, 1])
        self.assertNotIn("context", result["cookies"][0])
        self.assertIsNone(result["bundles"][0]["context"])
        for key in ("context", "origin_attributes", "partition"):
            with self.subTest(key=key):
                pair = [self.cookie("sessionid"), self.cookie("sessionid")]
                del pair[0][key]
                pair[1][key] = None
                self.assertEqual(len(self.run_model(pair)["bundles"]), 1)
                pair.reverse()
                self.assertEqual(len(self.run_model(pair)["bundles"]), 2)

    def test_chunks_duplicate_scope_and_warning_order(self):
        def c(suffix, **kw):
            return self.cookie("authjs.session-token" + suffix, **kw)
        cookies = [c(".0"), c(".1"), c(".3"), c(""), c(".3"), c(".99999999"),
                   c(".123456789"), c(".x")]
        result = self.run_model(cookies)
        warnings = result["bundles"][0]["warnings"]
        self.assertIn("SameSite", warnings[0])
        self.assertIn("Duplicate", warnings[1])
        self.assertEqual(len(warnings), 7)  # Every chunk conflicts with the base.
        self.assertEqual(result["cookies"][5]["chunk_index"], 99999999)
        self.assertEqual(list(result["cookies"][0])[-6:],
                         ["chunk_index", "chunk_base", "role", "evidence",
                          "rule_hints", "applicability"])
        self.assertEqual(result["cookies"][6]["role"], "unclassified")
        self.assertNotIn("chunk_index", result["cookies"][7])
        contiguous = self.run_model([c(".0"), c(".1")])
        self.assertEqual(len(contiguous["bundles"][0]["warnings"]), 1)
        different_scope = [c(".0"), c(".1")]
        different_scope[1]["path"] = "/other"
        self.assertEqual(len(self.run_model(different_scope)["bundles"][0]["warnings"]), 2)

    def test_unknown_metadata_and_existing_chunks_preserved(self):
        cookie = self.cookie("unknown", value="synthetic", expires=None,
                             chunk_index=4, arbitrary={"nested": [None, False]})
        result = self.run_model([cookie])
        for key, value in cookie.items():
            self.assertEqual(result["cookies"][0][key], value)
        self.assertNotIn("chunk_base", result["cookies"][0])
        self.assertEqual(len(result["bundles"][0]["warnings"]), 2)
        fetched = self.run_model([cookie], fetch=True)
        self.assertEqual(fetched["bundles"], [])
        self.assertEqual(fetched["cookies"][0]["applicability"], "unknown")

    def test_schema_errors_are_atomic(self):
        cookie = self.cookie("sessionid", role="original")
        valid = dict(schema_version=1, generic={}, frameworks=[])
        invalid = [dict(valid, schema_version=2), dict(valid, generic={"unknown": []}),
                   dict(valid, generic={"session": [False]}),
                   dict(valid, generic={"session": ["x"] * 513}),
                   dict(valid, frameworks=[dict(id="a", source="s", names=[],
                                               csrf_names=[], chunked=True)])]
        for rules in invalid:
            with self.subTest(rules=rules):
                result = self.run_model([cookie], rules)
                self.assertEqual(result, dict(cookies=[cookie], bundles=None, error=3))
        self.assertEqual(self.run_model([], valid), dict(cookies=[], bundles=[], error=0))

    def test_mixed_type_scopes_nested_fields_and_key_order_survive(self):
        scopes = ["3", 3, True, None,
                  {"id": 3, "future": [False, None, {"a": 1, "b": 2}]},
                  {"future": [False, None, {"b": 2, "a": 1}], "id": 3}]
        cookies = []
        for index, context in enumerate(scopes):
            cookie = self.cookie("sessionid", value="synthetic-" + str(index),
                                 secure=1, session_only="unknown", expires=4102444800.25,
                                 arbitrary={"records": [None, True, {"nested": [1, "1"]}]})
            cookie["context"] = context
            cookie["origin_attributes"] = {"firstPartyDomain": "top.test", "future": [1, False]}
            cookie["partition"] = {"topLevelSite": "https://top.test",
                                   "unknown": {"opaque": [None, {"x": "y"}]}}
            cookies.append(cookie)
        result = self.run_model(cookies)
        self.assertEqual(result["error"], 0)
        self.assertEqual([len(b["authentication"]) for b in result["bundles"]], [1, 1, 1, 1, 2])
        for before, after in zip(cookies, result["cookies"]):
            self.assertEqual(list(after)[:len(before)], list(before))
            for key, value in before.items():
                self.assertEqual(after[key], value)
            self.assertEqual(list(after)[-4:], ["role", "evidence", "rule_hints", "applicability"])
        # Partition objects compare structurally, but arrays retain ordering and types.
        pair = [dict(cookies[0]), dict(cookies[0])]
        pair[1]["partition"] = {"unknown": {"opaque": [None, {"x": "y"}]},
                                "topLevelSite": "https://top.test"}
        self.assertEqual(len(self.run_model(pair)["bundles"]), 1)
        pair[1]["partition"]["unknown"]["opaque"].reverse()
        self.assertEqual(len(self.run_model(pair)["bundles"]), 2)

    def test_invalid_record_containers_are_source_errors(self):
        for records in ({}, [3], [None], [self.cookie("sessionid"), []]):
            with self.subTest(records=records):
                self.assertEqual(self.run_model(records),
                                 dict(cookies=records, bundles=None, error=3))


if __name__ == "__main__":
    unittest.main()
