import json, re, shutil, sys, tempfile, unittest
from pathlib import Path
from unittest import mock
import yaml
FRAMEWORKS = Path(__file__).resolve().parent / "frameworks"
sys.path.insert(0, str(FRAMEWORKS))
import harness  # noqa: E402
class HarnessTests(unittest.TestCase):
    def test_lua_assertions_are_classified_but_crashes_are_unexpected(self):
        consumer = next(c for c in harness.load_registry()["consumers"] if c["id"] == "lua")
        expected = consumer["expected"]
        assertion = "wrong value (846433875314868224 instead of 0)\nin function 'fetch_new_table'"
        test = {"id": "lua.connection_string.fetch%20new%20table", "status": "failed", "message": assertion}
        self.assertEqual(harness.expected_result(test, expected)[0], "upstream_failure")
        wrong_value = {"id": "lua.dsn.fetch%20two%20values", "status": "failed",
                       "message": "wrong value (c instead of b)\nin function 'fetch2'"}
        self.assertEqual(harness.expected_result(wrong_value, expected)[0], "upstream_failure")
        close = dict(test, id="lua.connection_string.close%20objects",
                     message=assertion.replace("fetch_new_table", "check_close"))
        self.assertIsNone(harness.expected_result(close, expected))
        stack = "\n".join(f"#{i}  0x1234 in ?? ()" for i in range(5))
        stack += "\n#5  0x5678 in lua_pcallk ()"
        crashes = (f'Thread 1 "lua5.4" received signal SIGSEGV\n{stack}',
                   "Program received signal SIGABRT\n#0 in free\n#1 in cur_fetch",
                   "Program received signal SIGSEGV\n#0 in SQLGetData from libydb-odbc.so")
        for crash in crashes:
            self.assertIsNone(harness.expected_result(dict(test, message=crash), expected))
            broken = dict(test, status="broken", message=f"{assertion}\n{crash}")
            self.assertIsNone(harness.expected_result(broken, expected))

    def test_r_runtime_error_requires_the_expected_operation(self):
        expected = next(c["expected"] for c in harness.load_registry()["consumers"] if c["id"] == "r")
        error = {"kind": "error", "message": "Function sequence error", "calls": ["result_rows_affected"]}
        test = {"id": "r.dsn.rows_affected_query", "status": "failed", "problems": [error]}
        self.assertEqual(harness.expected_result(test, expected)[0], "upstream_failure")
        for other in (dict(error, calls=[]), dict(error, calls=["dbSendQuery"]), dict(error, kind="warning")):
            self.assertIsNone(harness.expected_result(dict(test, problems=[other]), expected))
        self.assertIsNone(harness.expected_result(dict(test, phase="setup"), expected))

    def test_r_missing_table_requires_a_prior_parser_error(self):
        consumer = next(c for c in harness.load_registry()["consumers"] if c["id"] == "r")
        expected = consumer["expected"]
        parser = {"message": "Error: mismatched input '255' expecting {AS, DEFAULT, NOT, NULL}"}
        missing = {"message": "Cannot find table '/local/dbitest' because it does not exist"}
        unrelated = {"message": "Error: unexpected internal data conversion failure"}
        test = {"id": "r.dsn.append_table_new", "status": "failed"}
        for problems in ([parser], [parser, missing]):
            self.assertEqual(harness.expected_result(dict(test, problems=problems), expected)[0], "unsupported")
        for problems in ([missing], [missing, parser], [parser, unrelated]):
            self.assertIsNone(harness.expected_result(dict(test, problems=problems), expected))
        for name in ("data_type_create_table", "roundtrip_field_types"):
            other_test = dict(test, id=f"r.dsn.{name}", problems=[parser, missing])
            self.assertIsNone(harness.expected_result(other_test, expected))

    def registry(self, change=lambda data, root: None):
        context = tempfile.TemporaryDirectory(); self.addCleanup(context.cleanup)
        root = Path(context.name) / "frameworks"; shutil.copytree(FRAMEWORKS, root)
        path = root / "registry.yaml"; data = yaml.safe_load(path.read_text())
        change(data, root); path.write_text(yaml.safe_dump(data, sort_keys=False)); return path
    def validate(self, tests, expected, test_rc=0, inventory=None, **inventory_fields):
        context = tempfile.TemporaryDirectory(); self.addCleanup(context.cleanup)
        root = Path(context.name); native, allure = root / "native", root / "allure"
        native.mkdir(); allure.mkdir(); (native / "results.json").write_text(json.dumps({"tests": tests, "inventory": inventory if inventory is not None else [t["id"] for t in tests], **inventory_fields}))
        for index in range(len(tests)): (allure / f"{index}-result.json").write_text("{}")
        with mock.patch.object(harness, "RESULTS", root):
            return harness.validate_results({"id": "sample", "expected": expected},
                                            native / "results.json", allure, test_rc)
    def test_registry_guards(self):
        registry = harness.load_registry()
        runs = list(harness.consumer_runs(registry))
        expected_run_ids = {
            consumer["id"] if mode == "all" else f"{consumer['id']}-{mode}"
            for consumer in registry["consumers"] for mode in (consumer.get("modes") or ["all"])
        }
        self.assertEqual({run["run_id"] for run in runs}, expected_run_ids)
        self.assertEqual(len(runs), len(expected_run_ids))
        self.assertEqual(harness.infrastructure_test_id("consumer", "dsn"),
                         "consumer.dsn.infrastructure")
        self.assertEqual(harness.infrastructure_test_id("consumer", "all"),
                         "consumer.infrastructure")
        def framework(data):
            return next(item for item in data["consumers"] if item["kind"] == "framework")
        def discovered(data):
            return next(item for item in data["consumers"]
                        if item.get("expected", {}).get("discovered"))
        def duplicate(data, _):
            data["consumers"].append(dict(data["consumers"][0]))
        def unpinned(data, _):
            data["consumers"][0]["runtime_image"] = "ubuntu:24.04"
        def unpinned_ydb(data, _):
            data["ydb"]["image"] = "ydbplatform/local-ydb:25.2.1"
        def changed_source(data, _):
            framework(data)["source"]["sha256"] = "0" * 64
        def add_classification(data, outcome, reason, consumer, pattern):
            data.setdefault("classifications", []).append({
                "outcome": outcome, "reason": reason, "match": "raw assertion", "tests": {consumer: [pattern]},
            })
        def broad_failure(data, _):
            consumer = discovered(data)
            add_classification(data, "unsupported", "too broad", consumer["id"],
                               f"{consumer['id']}.*.future_suite.*")
        def duplicate_classification(data, _):
            consumer = discovered(data)
            pattern = f"{consumer['id']}.*.future_suite.case"
            add_classification(data, "unsupported", "known failure", consumer["id"], pattern)
            add_classification(data, "skipped", "also skipped", consumer["id"], pattern)
        def empty_reason(data, _):
            consumer = discovered(data)
            add_classification(data, "unsupported", "", consumer["id"],
                               f"{consumer['id']}.*.future_suite.case")
        cases = [(duplicate, "duplicate consumer"),
                 (unpinned, "digest-pinned"),
                 (unpinned_ydb, "YDB image must provide logical affected-row statistics"),
                 (changed_source, "upstream.lock"),
                 (broad_failure, "suite-wide expected-result patterns"),
                 (duplicate_classification, "duplicate or unexplained expectations"),
                 (empty_reason, "reason must be a non-empty string")]
        def missing_reference(data, _):
            data["classifications"].append(dict(outcome="upstream_failure", reason="consumer bug",
                match="assertion", tests={"lua": ["lua.*.case"]}))
        def missing_reproducer(data, root):
            missing_reference(data, root)
            data["classifications"][-1]["reference"] = "https://example.org/issue/1"
        cases += [(missing_reference, "upstream reference is required"),
                  (missing_reproducer, "checked-in reproducer is required")]
        for change, message in cases:
            with self.subTest(message=message), self.assertRaisesRegex(harness.HarnessError, message):
                harness.load_registry(self.registry(change))
    def test_result_guards(self):
        required = {"required": ["sample.case"]}
        self.assertFalse(self.validate([{"id": "sample.case", "status": "passed"}], required))
        for tests, message in (([], "empty"), ([{"id": "other", "status": "passed"}], "missing"),
                               ([{"id": "sample.case", "status": "skipped"}], "status")):
            self.assertTrue(any(message in error for error in self.validate(tests, required)))
        fixed_failure = {"required": ["sample.case"],
                         "unsupported": {"sample.case": {"reason": "unsupported feature", "match": "raw assertion"}}}
        self.assertFalse(self.validate(
            [{"id": "sample.case", "status": "failed", "message": "raw assertion"}],
            fixed_failure, test_rc=1))
        discovered = {
            "discovered": True,
            "required": ["sample.*.*"],
            "unsupported": {"sample.legacy.knownFailure": {"reason": "unsupported feature", "match": "failed assertion"}},
            "skipped": {"sample.upstream.disabled": {"reason": "upstream gate", "match": "disabled upstream"}},
        }
        tests = [
            {"id": "sample.core.passes", "status": "passed"},
            {"id": "sample.future.newSuiteCase", "status": "passed"},
            {"id": "sample.legacy.knownFailure", "status": "failed", "message": "failed assertion"},
            {"id": "sample.upstream.disabled", "status": "skipped", "message": "disabled upstream"},
        ]
        self.assertFalse(self.validate(tests, discovered, test_rc=1))
        passing_failure = [dict(test) for test in tests]
        passing_failure[2] = {"id": "sample.legacy.knownFailure", "status": "passed"}
        self.assertTrue(any("for unsupported" in error
                            for error in self.validate(passing_failure, discovered)))
        _, counts = harness.validate_classified_results({t["id"]: t for t in passing_failure}, discovered)
        self.assertEqual(counts, {"passed": 2, "skipped": 1, "unexpected": 1})
        stale = dict(discovered)
        stale["unsupported"] = dict(discovered["unsupported"])
        stale["unsupported"]["sample.removed.case"] = {"reason": "stale", "match": "never"}
        self.assertTrue(any("pattern matched no tests" in error
                            for error in self.validate(tests, stale, test_rc=1)))
        ambiguous = {
            "discovered": True,
            "required": ["sample.*"],
            "unsupported": {"sample.*.knownFailure": {"reason": "unsupported feature", "match": "failure"}},
            "skipped": {"sample.legacy.*": {"reason": "upstream gate", "match": "failure"}},
        }
        self.assertTrue(any("ambiguous expected result" in error for error in self.validate(
            [{"id": "sample.legacy.knownFailure", "status": "failed", "message": "failure"}],
            ambiguous, test_rc=1)))
        self.assertTrue(any("although every reported test passed" in error for error in self.validate(
            [{"id": "sample.core.passes", "status": "passed"}],
            {"discovered": True, "required": ["sample.*"]}, test_rc=2)))
        for status, diagnostic, phase in [("failed", "fixture is broken", "test"),
                                           ("broken", "failed assertion", "test"),
                                           ("failed", "failed assertion", "setup")]:
            changed = [dict(t) for t in tests]
            changed[2].update(status=status, message=diagnostic, phase=phase)
            self.assertTrue(self.validate(changed, discovered, test_rc=1))
        for problems in ([{"kind": "failure", "message": "failed assertion"},
                          {"kind": "failure", "message": "unrelated defect"}],
                         [{"kind": "error", "message": "failed assertion"}]):
            changed = [dict(t) for t in tests]
            changed[2]["problems"] = problems
            self.assertTrue(self.validate(changed, discovered, test_rc=1))
        upstream = {"required": ["sample.case"], "upstream_failure": {
            "sample.case": {"reason": "reproduced consumer defect", "match": "consumer assertion"}}}
        self.assertFalse(self.validate(
            [{"id": "sample.case", "status": "failed", "message": "consumer assertion"}], upstream, test_rc=1))
        self.assertTrue(self.validate([{"id": "sample.case", "status": "passed"}], upstream))
        upstream["upstream_failure"]["sample.case"]["allow_pass"] = True
        self.assertFalse(self.validate([{"id": "sample.case", "status": "passed"}], upstream))
        for test in [{"id": "sample.case", "status": "failed", "message": "driver assertion"},
                     {"id": "sample.case", "status": "broken", "message": "consumer assertion"},
                     {"id": "sample.case", "status": "failed", "message": "consumer assertion", "phase": "setup"}]:
            self.assertTrue(self.validate([test], upstream))
        self.assertTrue(self.validate(tests, discovered, test_rc=-9))
        self.assertTrue(self.validate(tests, discovered, inventory=[t["id"] for t in tests] + ["sample.missing.row"]))
        rows = {
            "sample.function@pass": {"id": "sample.function@pass", "parent_id": "sample.function", "status": "passed"},
            "sample.function@fail": {"id": "sample.function@fail", "parent_id": "sample.function", "status": "failed", "message": "real defect"},
        }
        self.assertTrue(harness.validate_classified_results(rows, {"required": ["sample.*"]})[0])
        self.assertEqual(harness.matching_ids(rows, "sample.function"), set(rows))
        planned = dict(inventory=["sample.function"], inventory_kind="parents",
                       inventory_rows={"sample.function": 2})
        complete = [dict(test, status="passed") for test in rows.values()]
        expected = {"discovered": True, "required": ["sample.*"]}
        self.assertFalse(self.validate(complete, expected, **planned))
        self.assertTrue(any("data rows" in error for error in self.validate(complete[:1], expected, **planned)))
        self.assertEqual(harness.glob_ids(
            {"sample.one.alpha", "sample.two.beta", "sample.three.gamma"},
            "sample.{one,two}.{alpha,beta}"),
            {"sample.one.alpha", "sample.two.beta"})
        infrastructure = [{"id": "sample.dsn.infrastructure", "status": "broken",
                           "message": "fixture patch exited 2"}]
        errors = self.validate(infrastructure, discovered)
        self.assertEqual(errors, ["sample.dsn.infrastructure: fixture patch exited 2"])
        completed = {"id": "sample.dsn.case", "status": "passed"}
        errors = self.validate([completed, dict(infrastructure[0], message="report.R exited 1")],
                               discovered, inventory=[completed["id"]])
        self.assertIn("sample.dsn.infrastructure: report.R exited 1", errors)

    def test_manual_expected_reason_reaches_allure(self):
        context = tempfile.TemporaryDirectory(); self.addCleanup(context.cleanup)
        root = Path(context.name); native, allure = root / "native" / "results.json", root / "allure"
        native.parent.mkdir()
        native.write_text(json.dumps({"tests": [{
            "id": "sample.suite.knownFailure", "name": "known failure", "status": "failed",
            "message": "raw assertion", "trace": "raw stack", "start": 1, "stop": 2,
        }]}))
        config = {"classifications": [
            {"outcome": "unsupported", "reason": "manually classified reason", "match": "raw assertion",
             "tests": {"sample": ["sample.suite.knownFailure"]}},
        ]}
        expected = {"discovered": True, "required": ["sample.*.*"]}
        expected.update(harness.load_classifications(config, [{"id": "sample"}])["sample"])
        consumer = {"id": "sample", "expected": expected}
        harness.annotate_expected_results(consumer, native)
        metadata = {
            "consumer": "sample", "language": "C++", "tier": "core",
            "driver_commit": "commit", "runtime_version": "runtime", "ydb_image": "ydb",
            "connection_mode": "dsn", "run_id": "sample-dsn", "endpoint": "localhost:2136",
            "database": "/local", "package_sha256": "package",
            "upstream_revision": "revision", "upstream_sha256": "source",
        }
        harness.convert_allure(native, allure, metadata)
        result = json.loads(next(allure.glob("*-result.json")).read_text())
        self.assertEqual(result["statusDetails"]["message"],
                         "Expected unsupported: manually classified reason\nReported FAILED: raw assertion")
        self.assertTrue(result["statusDetails"]["known"])
        self.assertEqual(json.loads(native.read_text())["tests"][0]["message"], "raw assertion")
        self.assertIn("raw stack", result["statusDetails"]["trace"])
        self.assertIn({"name": "originalStatus", "value": "failed"}, result["labels"])
    def test_allure_ids_include_connection_mode(self):
        context = tempfile.TemporaryDirectory(); self.addCleanup(context.cleanup)
        root = Path(context.name); identities = []
        for mode in ("dsn", "connection_string"):
            native, allure = root / mode / "native" / "results.json", root / mode / "allure"
            native.parent.mkdir(parents=True)
            native.write_text(json.dumps({"tests": [{
                "id": harness.infrastructure_test_id("qt", mode), "name": "infrastructure",
                "status": "broken", "start": 1, "stop": 2, "message": "failure"}]}))
            metadata = {"consumer": "qt", "language": "C++", "tier": "core",
                        "driver_commit": "commit", "runtime_version": "6.4.2",
                        "ydb_image": "ydb", "connection_mode": mode,
                        "run_id": f"qt-{mode}", "endpoint": "localhost:2136",
                        "database": "/local", "package_sha256": "package",
                        "upstream_revision": "revision", "upstream_sha256": "source"}
            harness.convert_allure(native, allure, metadata)
            result = json.loads(next(allure.glob("*-result.json")).read_text())
            identities.append((result["uuid"], result["historyId"], result["testCaseId"]))
        self.assertEqual(len({identity[0] for identity in identities}), 2)
        self.assertEqual(len({identity[1] for identity in identities}), 2)
        self.assertEqual(len({identity[2] for identity in identities}), 2)
    def test_aggregation_preserves_attachments_and_rejects_mixed_packages(self):
        context = tempfile.TemporaryDirectory(); self.addCleanup(context.cleanup)
        root = Path(context.name); source = root / "input"; source.mkdir()
        for run_id in ("sample-dsn", "sample-connection_string"):
            artifact = source / run_id
            (artifact / "native").mkdir(parents=True)
            (artifact / "allure").mkdir()
            (artifact / "native/results.json").write_text(json.dumps({"tests": [{"id": run_id, "status": "passed"}]}))
            metadata = {"run_id": run_id, "driver_commit": "commit", "package_sha256": "package", "ydb_image": "ydb"}
            (artifact / "metadata.json").write_text(json.dumps(metadata))
            (artifact / "validation.json").write_text(json.dumps({"ok": True, "test_count": 1, "counts": {"passed": 1}}))
            attachment = run_id + ".txt"
            (artifact / "allure" / attachment).write_text("raw diagnostic")
            (artifact / "allure" / (run_id + "-result.json")).write_text(json.dumps({"attachments": [{"source": attachment}]}))
        runs = [{"run_id": path.name} for path in source.iterdir()]
        with mock.patch.object(harness, "load_registry", return_value={}), mock.patch.object(harness, "consumer_runs", return_value=runs):
            self.assertEqual(harness.aggregate(source, root / "good"), 0)
            self.assertTrue((root / "good/allure-results/sample-dsn.txt").is_file())
            path = source / "sample-dsn/metadata.json"
            value = json.loads(path.read_text()); value["package_sha256"] = "another-package"
            path.write_text(json.dumps(value))
            self.assertEqual(harness.aggregate(source, root / "mixed"), 1)
            shutil.rmtree(source / "sample-dsn")
            self.assertEqual(harness.aggregate(source, root / "missing"), 1)

    def test_qt_fixture_patch_is_reviewable(self):
        patch = (FRAMEWORKS / "qt" / "ydb.patch").read_text()
        lock = yaml.safe_load((FRAMEWORKS / "qt" / "upstream.lock").read_text())
        runner = (FRAMEWORKS / "qt" / "run-tests").read_text()
        self.assertIn(f"Applies to qtbase revision {lock['revision']}.", patch)
        self.assertIn('["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-i", patch]', runner)
        self.assertNotIn("adapt_fixtures", runner)
        self.assertNotIn("re.subn", runner)
        self.assertNotIn("retry", runner)
        self.assertNotIn("YDB_QT_TEST_MODE", runner + patch)
        self.assertIn("Path(root).chmod(0o755)", runner)
        self.assertIn("fixture patch exited", runner)
        self.assertIn('q.exec("drop table if exists " + tableName)', patch)
        self.assertIn('"qsqldatabase": {"transaction"}', runner)
        changed = [line for line in patch.splitlines()
                   if line[:1] in {"+", "-"} and not line.startswith(("+++", "---"))]
        assertion = re.compile(r"\b(?:QCOMPARE|QVERIFY|QFAIL|QSKIP|QEXPECT_FAIL)\b")
        string_literal = re.compile(r'"(?:\\.|[^"\\])*"')
        def assertion_shape(line):
            shape = re.sub(r"\s+", "", string_literal.sub('""', line[1:]))
            if shape.startswith("QVERIFY(q.prepare("):
                return "QVERIFY(q.prepare(...))"
            return shape
        removed_assertions = [assertion_shape(line) for line in changed
                              if line.startswith("-") and assertion.search(line)]
        added_assertions = [assertion_shape(line) for line in changed
                            if line.startswith("+") and assertion.search(line)]
        self.assertCountEqual(added_assertions, removed_assertions)
        self.assertFalse(any(line.startswith("-") and re.search(r"\bq\.(?:addBindValue|bindValue)\(", line)
                             for line in changed), "Fixture patches must preserve original parameter bindings")
        removed_keys = [line for line in changed
                        if line.startswith("-") and "primary key" in line.lower()]
        added_keys = [line for line in changed
                      if line.startswith("+") and "primary key" in line.lower()]
        self.assertGreaterEqual(len(added_keys), len(removed_keys))
class PackageContractTests(unittest.TestCase):
    def setUp(self):
        context = tempfile.TemporaryDirectory(); self.addCleanup(context.cleanup)
        self.root = Path(context.name)
        self.architecture = harness.command(["dpkg", "--print-architecture"], capture=True).stdout.strip()

    def package(self, version, name="ydb-odbc", architecture=None):
        architecture = architecture or self.architecture
        root = self.root / f"{name}-{version}-{architecture}"
        (root / "DEBIAN").mkdir(parents=True, exist_ok=True)
        (root / "DEBIAN/control").write_text(
            f"Package: {name}\nVersion: {version}\nArchitecture: {architecture}\n"
            "Maintainer: Package Contract <packages@example.org>\nDescription: Test package metadata\n")
        artifact = self.root / f"{root.name}.deb"
        harness.command(["dpkg-deb", "--build", "--root-owner-group", root, artifact], capture=True)
        return artifact

    def test_previous_package_identity_and_version_are_checked(self):
        current, previous = self.package("3.25.0"), self.package("3.22.0")
        digest = harness.hashlib.sha256(previous.read_bytes()).hexdigest()
        path, packages = harness.inspect_upgrade_packages(current, previous, digest)
        self.assertEqual(path, previous.resolve())
        self.assertEqual(packages["previous"]["version"], "3.22.0")
        self.assertEqual(packages["previous"]["sha256"], digest)
        bad_architecture = "arm64" if self.architecture != "arm64" else "amd64"
        for artifact, checksum, diagnostic in (
                (None, None, "requires --previous-package"),
                (self.root / "missing.deb", None, "previous package is missing"),
                (current, None, "must be older"),
                (self.package("3.26.0"), None, "must be older"),
                (self.package("3.22.0", name="another-driver"), None, "not the ydb-odbc package"),
                (self.package("3.22.0", architecture=bad_architecture), None, "wrong architecture"),
                (previous, "0" * 64, "checksum mismatch"),
                (previous, "invalid", "invalid previous package SHA256")):
            with self.subTest(diagnostic=diagnostic), self.assertRaisesRegex(harness.HarnessError, diagnostic):
                harness.inspect_upgrade_packages(current, artifact, checksum)
        with self.assertRaisesRegex(harness.HarnessError, "current artifact is not"):
            harness.inspect_upgrade_packages(self.package("3.25.0", name="another-driver"), previous)

    def test_upgrade_requires_an_explicit_previous_package(self):
        current, previous = self.package("3.25.0"), self.package("3.22.0")
        native = self.root / "native"; native.mkdir()
        baseline = ["package.clean_install", "package.reinstall", "package.remove", "package.replacement"]
        with mock.patch.dict(harness.os.environ, {}, clear=True), mock.patch.object(
                harness, "record_case", return_value=False) as record:
            self.assertEqual(harness.package_suite(current, native), 0)
            self.assertEqual([call.args[1] for call in record.call_args_list], baseline)
            self.assertFalse((native / "package-upgrade.json").exists())
            record.reset_mock()
            self.assertEqual(harness.package_suite(current, native, previous,
                previous_source="https://example.org/previous-build"), 0)
            self.assertEqual([call.args[1] for call in record.call_args_list],
                             baseline[:1] + ["package.upgrade"] + baseline[1:])
        provenance = json.loads((native / "package-upgrade.json").read_text())
        self.assertEqual(provenance["previous"]["source"], "https://example.org/previous-build")
        self.assertEqual(provenance["previous"]["sha256"], harness.hashlib.sha256(previous.read_bytes()).hexdigest())
        with mock.patch.object(harness, "record_case") as record:
            with self.assertRaisesRegex(harness.HarnessError, "must be older"):
                harness.package_suite(current, native, current)
            record.assert_not_called()

    def test_launcher_mounts_the_previous_package_read_only(self):
        current, previous = self.package("3.25.0"), self.package("3.22.0")
        consumer = next(c for c in harness.load_registry()["consumers"] if c["kind"] == "package")
        digest = harness.hashlib.sha256(previous.read_bytes()).hexdigest()
        environment = {"DRIVER_COMMIT": "current", "YDB_TEST_IMAGE": "ydbplatform/local-ydb:trunk",
                       "YDB_ENDPOINT": "localhost:2136", "YDB_DATABASE": "/local"}
        with mock.patch.dict(harness.os.environ, environment, clear=True), mock.patch.object(
                harness, "inspect_upgrade_packages", return_value=(previous, {})) as inspect, mock.patch.object(
                harness, "command", return_value=mock.Mock(returncode=0)) as command:
            self.assertEqual(harness.launch_consumer(consumer["id"], "all", consumer["runtime_image"],
                current, self.root / "results", previous, digest, "historical-build"), 0)
        inspect.assert_called_once_with(current.resolve(), previous, digest)
        args = command.call_args_list[-1].args[0]
        self.assertIn(f"{previous}:/previous-package/ydb-odbc.deb:ro", args)
        self.assertIn("ODBC_PREVIOUS_PACKAGE=/previous-package/ydb-odbc.deb", args)
        self.assertIn(f"ODBC_PREVIOUS_PACKAGE_SHA256={digest}", args)
        self.assertIn("ODBC_PREVIOUS_PACKAGE_SOURCE=historical-build", args)

if __name__ == "__main__": unittest.main()
