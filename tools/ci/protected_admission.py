"""Protected owner decisions and serialized, revision-bound squash admission."""

import base64
import hashlib
import json
import os
import subprocess
import tempfile
from datetime import UTC, datetime, timedelta
from pathlib import Path
from typing import Any

from github_admission import GitHub, report

LEDGER_BRANCH = "ci-admission-ledger"
LEDGER_PATH = "admission-ledger.jsonl"
MAX_LEDGER_BYTES = 700000
MAX_DECISION_BYTES = 8192
MAX_VALIDITY = timedelta(hours=24)
REVISION_KEYS = ("head", "base", "candidate")
EVENT_KEYS = {
    "repository_id",
    "pr",
    "head",
    "base",
    "candidate",
    "block",
    "operation",
    "reason",
    "previous",
    "evidence",
    "issued_at",
    "expires_at",
}


def canonical(value: Any) -> bytes:
    return json.dumps(
        value, sort_keys=True, separators=(",", ":"), ensure_ascii=True
    ).encode("ascii")


def digest(value: Any) -> str:
    return hashlib.sha256(canonical(value)).hexdigest()


def utc_now() -> datetime:
    return datetime.now(UTC)


def timestamp(value: str) -> datetime:
    result = datetime.fromisoformat(value)
    if result.tzinfo is None or result.utcoffset() != timedelta(0):
        raise ValueError("UTC timestamp required")
    return result


def event_scope(event: dict[str, Any]) -> tuple:
    return (
        event["repository_id"],
        event["pr"],
        *(event[key] for key in REVISION_KEYS),
        event["block"],
    )


def evidence_id(snapshot: dict[str, Any], block: str) -> str:
    return digest(
        {
            "execution": snapshot["blocks"][block]["execution"],
            "source": snapshot["sources"].get(block),
        }
    )


def verify_signature(
    event: dict[str, Any], signature: str, public_key: str
) -> None:
    message = canonical(event)
    if len(message) > MAX_DECISION_BYTES or len(signature) > 8192:
        raise ValueError("Decision exceeds size limit")
    raw_signature = base64.b64decode(signature, validate=True)
    with tempfile.TemporaryDirectory() as directory:
        key_path = Path(directory) / "owner.pem"
        signature_path = Path(directory) / "decision.sig"
        key_path.write_text(public_key, encoding="utf-8")
        signature_path.write_bytes(raw_signature)
        result = subprocess.run(
            [
                "openssl",
                "dgst",
                "-sha256",
                "-verify",
                str(key_path),
                "-signature",
                str(signature_path),
            ],
            input=message,
            capture_output=True,
            check=False,
            timeout=10,
        )
    if result.returncode:
        raise ValueError("Owner signature rejected")


class Ledger:
    """The protected ref is the durable source of decision history."""

    def __init__(self, api: GitHub) -> None:
        self.api = api
        item = api.get(f"/contents/{LEDGER_PATH}?ref={LEDGER_BRANCH}")
        if item["type"] != "file" or item["encoding"] != "base64":
            raise RuntimeError("Invalid ledger file")
        self.blob = item["sha"]
        self.raw = base64.b64decode(item["content"])
        if len(self.raw) > MAX_LEDGER_BYTES or (
            self.raw and not self.raw.endswith(b"\n")
        ):
            raise RuntimeError("Ledger is oversized or incomplete")
        self.records = [json.loads(line) for line in self.raw.splitlines()]
        self.latest: dict[tuple, dict[str, Any]] = {}
        self.ids: set[str] = set()
        previous = None
        for record in self.records:
            payload = record["payload"]
            if record["previous_record"] != previous or record["id"] != digest(
                {"previous_record": previous, "payload": payload}
            ):
                raise RuntimeError("Ledger chain is invalid")
            previous = record["id"]
            if payload["kind"] == "decision":
                self._index_decision(payload)

    def _index_decision(self, payload: dict[str, Any]) -> None:
        event = payload["event"]
        identifier = digest(event)
        scope = event_scope(event)
        previous = self.latest.get(scope)
        if (
            identifier in self.ids
            or event["previous"] != (digest(previous["event"]) if previous else None)
        ):
            raise RuntimeError("Decision chain is invalid")
        self.ids.add(identifier)
        self.latest[scope] = payload

    def append(self, payload: dict[str, Any]) -> None:
        previous = self.records[-1]["id"] if self.records else None
        record = {"previous_record": previous, "payload": payload}
        record["id"] = digest(record)
        updated = self.raw + canonical(record) + b"\n"
        if len(updated) > MAX_LEDGER_BYTES:
            raise RuntimeError("Ledger capacity exhausted; stop and migrate safely")
        # A stale blob SHA is rejected by GitHub. Never retry a write blindly.
        response = self.api.request(
            f"/contents/{LEDGER_PATH}",
            {
                "message": f"Append admission audit {record['id'][:12]}",
                "content": base64.b64encode(updated).decode("ascii"),
                "sha": self.blob,
                "branch": LEDGER_BRANCH,
            },
            method="PUT",
        )
        self.blob = response["content"]["sha"]
        self.raw = updated
        self.records.append(record)
        if payload["kind"] == "decision":
            self._index_decision(payload)


def key_id(public_key: str) -> str:
    return hashlib.sha256(public_key.strip().encode("utf-8")).hexdigest()


def validate_decision(
    event: dict[str, Any],
    snapshot: dict[str, Any],
    repository_id: int,
    ledger: Ledger,
    now: datetime,
) -> None:
    if set(event) != EVENT_KEYS:
        raise ValueError("Invalid signed decision fields")
    if (
        type(event["repository_id"]) is not int
        or type(event["pr"]) is not int
        or event["repository_id"] != repository_id
        or event["pr"] != snapshot["pr"]
        or any(event[key] != snapshot[key] for key in REVISION_KEYS)
        or event["block"] not in snapshot["blocks"]
        or event["operation"] not in {"accept", "revoke"}
        or not isinstance(event["reason"], str)
        or not event["reason"].strip()
    ):
        raise ValueError("Decision does not match the current PR and block")
    issued = timestamp(event["issued_at"])
    expires = timestamp(event["expires_at"])
    if not issued <= now < expires or expires - issued > MAX_VALIDITY:
        raise ValueError("Decision is expired or has invalid validity interval")
    previous = ledger.latest.get(event_scope(event))
    expected = digest(previous["event"]) if previous else None
    if event["previous"] != expected or digest(event) in ledger.ids:
        raise ValueError("Stale or replayed decision")
    if event["evidence"] != evidence_id(snapshot, event["block"]):
        raise ValueError("Execution evidence changed")


def protected_blocks(
    snapshot: dict[str, Any],
    repository_id: int,
    ledger: Ledger,
    public_key: str,
    now: datetime,
) -> dict[str, dict[str, Any]]:
    result = {}
    for block, status in snapshot["blocks"].items():
        execution = status["execution"]
        item = {
            "repository_id": repository_id,
            "pr": snapshot["pr"],
            **{key: snapshot[key] for key in REVISION_KEYS},
            "block": block,
        }
        decision = ledger.latest.get(event_scope(item))
        waived = False
        if decision:
            event = decision["event"]
            if (
                event["operation"] == "accept"
                and decision["key_id"] == key_id(public_key)
                and now < timestamp(event["expires_at"])
                and event["evidence"] == evidence_id(snapshot, block)
            ):
                verify_signature(event, decision["signature"], public_key)
                waived = True
        result[block] = {
            "execution": execution,
            "admission": "PASS"
            if execution == "PASS"
            else ("WAIVED" if waived else "PENDING"),
            "evidence": evidence_id(snapshot, block),
            "previous": digest(decision["event"]) if decision else None,
            "reason": decision["event"]["reason"] if waived else None,
        }
    return result


def validate_ruleset(
    ruleset: dict[str, Any],
    repository: str,
    branch: str,
    bypass: list[dict[str, Any]],
    required_rules: set[str],
) -> dict[str, Any]:
    ref = ruleset["conditions"]["ref_name"]
    allowed_refs = [f"refs/heads/{branch}"]
    if branch == "main":
        allowed_refs.append("~DEFAULT_BRANCH")
    if (
        ruleset["source"] != repository
        or ruleset["source_type"] != "Repository"
        or ruleset["target"] != "branch"
        or ruleset["enforcement"] != "active"
        or ref["exclude"]
        or len(ref["include"]) != 1
        or ref["include"][0] not in allowed_refs
        or ruleset.get("bypass_actors") != bypass
    ):
        raise RuntimeError("Required ruleset is not exclusively configured")
    rules = {rule["type"]: rule for rule in ruleset["rules"]}
    if not required_rules <= rules.keys():
        raise RuntimeError("Required protection is absent")
    return rules


def read_attested_ruleset(
    api: GitHub, rule_id: int, attestation: dict[str, Any]
) -> dict[str, Any]:
    live = api.get(f"/rulesets/{rule_id}")
    approved = attestation.get(str(rule_id))
    # GitHub hides bypass_actors from read-only identities. Do not grant the
    # controller admin write merely to read them. The administrator attests
    # the exact configuration in the protected environment instead.
    if approved is None:
        raise RuntimeError("Administrator ruleset attestation is missing")
    fields = (
        "id",
        "name",
        "source",
        "source_type",
        "target",
        "enforcement",
        "conditions",
        "rules",
        "updated_at",
    )
    if any(field not in live or live[field] != approved.get(field) for field in fields):
        raise RuntimeError("Ruleset changed after administrator attestation")
    bypass = approved.get("bypass_actors")
    if bypass is None or ("bypass_actors" in live and live["bypass_actors"] != bypass):
        raise RuntimeError("Ruleset bypass actors are not attested")
    return {**live, "bypass_actors": bypass}


def verify_deployment(api: GitHub, repository: str, app_id: int) -> None:
    """Fail closed unless the administrative separation is attested and current."""
    if api.get("")["default_branch"] != "main":
        raise RuntimeError("Main is no longer the default branch")
    attestation = json.loads(os.environ["CI_RULESET_ATTESTATION"])
    app = {"actor_type": "Integration", "actor_id": app_id}
    for branch, variable, mode in (
        ("main", "CI_MAIN_WRITER_RULESET", "pull_request"),
        (LEDGER_BRANCH, "CI_LEDGER_WRITER_RULESET", "always"),
    ):
        rules = validate_ruleset(
            read_attested_ruleset(api, int(os.environ[variable]), attestation),
            repository,
            branch,
            [{**app, "bypass_mode": mode}],
            {"update"},
        )
        if set(rules) != {"update"} or rules["update"].get("parameters", {}).get(
            "update_allows_fetch_and_merge", False
        ):
            raise RuntimeError("Writer ruleset must restrict updates only")
    main_rules = validate_ruleset(
        read_attested_ruleset(
            api, int(os.environ["CI_MAIN_CORE_RULESET"]), attestation
        ),
        repository,
        "main",
        [],
        {
            "deletion",
            "non_fast_forward",
            "required_linear_history",
            "pull_request",
            "code_scanning",
        },
    )
    pr_rule = main_rules["pull_request"]["parameters"]
    if (
        pr_rule["allowed_merge_methods"] != ["squash"]
        or not pr_rule["required_review_thread_resolution"]
    ):
        raise RuntimeError("Native squash and review protections must remain")
    tools = main_rules["code_scanning"]["parameters"]["code_scanning_tools"]
    if {
        "tool": "CodeQL",
        "security_alerts_threshold": "high_or_higher",
        "alerts_threshold": "errors",
    } not in tools:
        raise RuntimeError("Native CodeQL alert thresholds must remain")
    validate_ruleset(
        read_attested_ruleset(
            api, int(os.environ["CI_LEDGER_CORE_RULESET"]), attestation
        ),
        repository,
        LEDGER_BRANCH,
        [],
        {"deletion", "non_fast_forward"},
    )


def require_expected(snapshot: dict[str, Any], expected: dict[str, str]) -> None:
    if any(snapshot[key] != expected[key] for key in REVISION_KEYS):
        raise RuntimeError("Requested PR revision is stale")


def merge_snapshot(
    api: GitHub,
    number: int,
    expected: dict[str, str],
    repository_id: int,
    ledger: Ledger,
    public_key: str,
) -> tuple[dict[str, Any], dict[str, Any]]:
    snapshot = report(api, number, include_comments=False)
    require_expected(snapshot, expected)
    pr = api.get(f"/pulls/{number}")
    if pr["draft"] or not snapshot["policy_integrity"]:
        raise RuntimeError("Draft or policy-changing PR requires separate review")
    if (
        pr["state"] != "open"
        or pr["head"]["sha"] != expected["head"]
        or pr["base"]["sha"] != expected["base"]
        or pr.get("merge_commit_sha") != expected["candidate"]
    ):
        raise RuntimeError("PR revision changed after evidence collection")
    blocks = protected_blocks(snapshot, repository_id, ledger, public_key, utc_now())
    if not blocks or any(
        item["admission"] not in {"PASS", "WAIVED"} for item in blocks.values()
    ):
        raise RuntimeError("Protected admission is incomplete")
    return snapshot, blocks


def main() -> None:
    if os.environ.get("GITHUB_REF") != "refs/heads/main":
        raise RuntimeError("Protected controller requires main")
    repository = os.environ["GITHUB_REPOSITORY"]
    api = GitHub(repository, os.environ["CI_APP_TOKEN"])
    repository_id = api.get("")["id"]
    if api.get("/git/ref/heads/main")["object"]["sha"] != os.environ["GITHUB_SHA"]:
        raise RuntimeError("Controller checkout is not the current main")
    verify_deployment(api, repository, int(os.environ["CI_APP_ID"]))
    public_key = os.environ["CI_OWNER_PUBLIC_KEY"]
    if not public_key.strip():
        raise RuntimeError("Owner public key is not configured")
    number = int(os.environ["CI_PR"])
    operation = os.environ["CI_OPERATION"]
    ledger = Ledger(api)
    snapshot = report(api, number, include_comments=False)
    blocks = protected_blocks(snapshot, repository_id, ledger, public_key, utc_now())
    print(
        json.dumps(
            {
                "repository_id": repository_id,
                "pr": number,
                **{key: snapshot[key] for key in REVISION_KEYS},
                "policy_integrity": snapshot["policy_integrity"],
                "blocks": blocks,
            },
            indent=2,
        )
    )
    if operation == "inspect":
        return
    if os.environ.get("CI_ENABLED") != "true":
        raise RuntimeError("Protected writes are not enabled")
    run_id = os.environ["GITHUB_RUN_ID"]
    if operation == "decision":
        event = json.loads(os.environ["CI_DECISION"])
        signature = os.environ["CI_SIGNATURE"]
        verify_signature(event, signature, public_key)
        validate_decision(event, snapshot, repository_id, ledger, utc_now())
        ledger.append(
            {
                "kind": "decision",
                "event": event,
                "signature": signature,
                "key_id": key_id(public_key),
                "run_id": run_id,
                "recorded_at": utc_now().isoformat(),
            }
        )
        return
    if operation != "merge":
        raise ValueError("Unknown operation")
    expected = {key: os.environ[f"CI_{key.upper()}"] for key in REVISION_KEYS}
    snapshot, blocks = merge_snapshot(
        api, number, expected, repository_id, ledger, public_key
    )
    intent = {
        "kind": "merge-intent",
        "repository_id": repository_id,
        "pr": number,
        **expected,
        "blocks": blocks,
        "run_id": run_id,
        "recorded_at": utc_now().isoformat(),
    }
    ledger.append(intent)
    # Re-read everything after recording intent. Only this App may merge main.
    final_ledger = Ledger(api)
    if final_ledger.blob != ledger.blob:
        raise RuntimeError("Admission ledger changed during merge")
    _, final_blocks = merge_snapshot(
        api, number, expected, repository_id, final_ledger, public_key
    )
    if final_blocks != blocks:
        raise RuntimeError("Admission evidence changed during merge")
    verify_deployment(api, repository, int(os.environ["CI_APP_ID"]))
    response = api.request(
        f"/pulls/{number}/merge",
        {"sha": expected["head"], "merge_method": "squash"},
        method="PUT",
    )
    ledger.append(
        {
            "kind": "merge-result",
            "intent": digest(intent),
            "response": response,
            "run_id": run_id,
            "recorded_at": utc_now().isoformat(),
        }
    )
    if not response.get("merged"):
        raise RuntimeError("GitHub refused to merge")


if __name__ == "__main__":
    main()
