"""Protected owner decisions and serialized, revision-bound squash admission."""

import base64
import hashlib
import json
import os
import re
import subprocess
import tempfile
from datetime import UTC, datetime, timedelta
from pathlib import Path
from typing import Any

from admission import Revision
from github_admission import GitHub, latest_runs, report, run_attempts

LEDGER_BRANCH = "ci-admission-ledger"
LEDGER_PATH = "admission-ledger.jsonl"
MAX_LEDGER_BYTES = 700000
MAX_DECISION_BYTES = 8192
MAX_VALIDITY = timedelta(hours=24)
REVISION_KEYS = ("head", "base", "candidate")
GITHUB_ACTIONS_APP_ID = 15368
NATIVE_REQUIRED_CHECKS = {"Small / Linux", "ASan + UBSan / Linux", "Medium / MacOS"}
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


def verify_signature(event: dict[str, Any], signature: str, public_key: str) -> None:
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

    def require_resolved_intents(self, repository_id: int, number: int) -> None:
        pending = set()
        for record in self.records:
            payload = record["payload"]
            if payload["kind"] == "merge-intent":
                if (
                    payload["repository_id"] == repository_id
                    and payload["pr"] == number
                ):
                    pending.add(digest(payload))
            elif payload["kind"] == "merge-result" and definitive_merge_response(
                payload.get("response")
            ):
                pending.discard(payload["intent"])
        if pending:
            raise RuntimeError(
                "Unresolved merge intent requires explicit reconciliation"
            )

    def _index_decision(self, payload: dict[str, Any]) -> None:
        event = payload["event"]
        identifier = digest(event)
        scope = event_scope(event)
        previous = self.latest.get(scope)
        if identifier in self.ids or event["previous"] != (
            digest(previous["event"]) if previous else None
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


def validate_fixture_reconciliation(
    ledger: Ledger,
    event: dict[str, Any],
    signature: str,
    public_key: str,
    evidence: dict[str, Any],
) -> dict[str, Any]:
    """Validate a fixture audit record without authorizing production recovery.

    Evidence is an independently supplied fixture observation, not a live API
    contract. Only a positive, exact merge observation is supported.
    """
    verify_signature(event, signature, public_key)
    matches = [
        record["payload"]
        for record in ledger.records
        if record["payload"]["kind"] == "merge-intent"
        and digest(record["payload"]) == event.get("intent")
    ]
    if len(matches) != 1:
        raise ValueError("Unknown or ambiguous intent")
    intent = matches[0]
    identity = {key: intent[key] for key in ("repository_id", "pr", *REVISION_KEYS)}
    if any(
        record["payload"].get("intent") == digest(intent)
        and (
            record["payload"]["kind"] == "fixture-reconciliation"
            or (
                record["payload"]["kind"] == "merge-result"
                and definitive_merge_response(record["payload"].get("response"))
            )
        )
        for record in ledger.records
    ):
        raise ValueError("Intent already has a terminal record")
    expected = {
        "operation": "fixture-reconciliation",
        "intent": digest(intent),
        **identity,
        "result": "merged",
        "evidence": digest(evidence),
        "previous": ledger.records[-1]["id"],
    }
    if canonical(event) != canonical(expected):
        raise ValueError("Reconciliation identity or evidence mismatch")
    if (
        evidence.get("source") != "github-merge-event-fixture"
        or evidence.get("merged") is not True
        or canonical({key: evidence.get(key) for key in identity})
        != canonical(identity)
        or not re.fullmatch(r"[0-9a-f]{40}", evidence.get("merge_sha", ""))
        or type(evidence.get("event_id")) is not int
        or evidence["event_id"] <= 0
    ):
        raise ValueError("Unknown or inconsistent merge evidence")
    if any(
        record["payload"]["kind"] == "fixture-reconciliation"
        and record["payload"]["evidence"]["event_id"] == evidence["event_id"]
        for record in ledger.records
    ):
        raise ValueError("Merge event already recorded")
    return {
        "kind": "fixture-reconciliation",
        "intent": digest(intent),
        "event": event,
        "signature": signature,
        "key_id": key_id(public_key),
        "evidence": evidence,
    }


def append_fixture_reconciliation(
    ledger: Ledger,
    event: dict[str, Any],
    signature: str,
    public_key: str,
    evidence: dict[str, Any],
) -> dict[str, Any]:
    """Append a signed fixture-only reconciliation after a fresh ledger read."""
    current = Ledger(ledger.api)
    if current.blob != ledger.blob or current.raw != ledger.raw:
        raise RuntimeError("Ledger changed; reconciliation remains on HOLD")
    payload = validate_fixture_reconciliation(
        current, event, signature, public_key, evidence
    )
    current.append(payload)
    return payload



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
            "waiver_expires_at": decision["event"]["expires_at"] if waived else None,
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
            "required_status_checks",
            "code_scanning",
        },
    )
    validate_native_gates(main_rules)
    validate_ruleset(
        read_attested_ruleset(
            api, int(os.environ["CI_LEDGER_CORE_RULESET"]), attestation
        ),
        repository,
        LEDGER_BRANCH,
        [],
        {"deletion", "non_fast_forward"},
    )


def validate_native_gates(main_rules: dict[str, Any]) -> None:
    pr_rule = main_rules["pull_request"].get("parameters", {})
    approvals = pr_rule.get("required_approving_review_count")
    if (
        pr_rule.get("allowed_merge_methods") != ["squash"]
        or pr_rule.get("required_review_thread_resolution") is not True
        or type(approvals) is not int
        or approvals < 1
        or pr_rule.get("dismiss_stale_reviews_on_push") is not True
        or pr_rule.get("require_last_push_approval") is not True
    ):
        raise RuntimeError(
            "Native squash and independent current-review gates are required"
        )
    status_rule = main_rules.get("required_status_checks", {}).get("parameters", {})
    app_checks = {
        check["context"]
        for check in status_rule.get("required_status_checks", [])
        if check.get("integration_id") == GITHUB_ACTIONS_APP_ID
    }
    if (
        status_rule.get("strict_required_status_checks_policy") is not True
        or not NATIVE_REQUIRED_CHECKS <= app_checks
    ):
        raise RuntimeError("Strict GitHub Actions checks are required on main")
    tools = main_rules["code_scanning"]["parameters"]["code_scanning_tools"]
    if {
        "tool": "CodeQL",
        "security_alerts_threshold": "high_or_higher",
        "alerts_threshold": "errors",
    } not in tools:
        raise RuntimeError("Native CodeQL alert thresholds must remain")


def require_expected(snapshot: dict[str, Any], expected: dict[str, str]) -> None:
    if any(snapshot[key] != expected[key] for key in REVISION_KEYS):
        raise RuntimeError("Requested PR revision is stale")


def independent_approval(
    api: GitHub, number: int, head: str, author_id: int
) -> dict[str, int]:
    if type(author_id) is not int:
        raise RuntimeError("PR author identity is unavailable")
    latest = {}
    # GitHub returns reviews in chronological order. Comments and pending drafts
    # do not change a reviewer's decision.
    for review in api.pages(f"/pulls/{number}/reviews"):
        reviewer = review.get("user") or {}
        reviewer_id = reviewer.get("id")
        if (
            reviewer.get("type") == "User"
            and type(reviewer_id) is int
            and reviewer_id != author_id
            and review["state"] not in {"COMMENTED", "PENDING"}
        ):
            latest[reviewer_id] = review
    for reviewer_id, review in sorted(latest.items()):
        if (
            review["state"] != "APPROVED"
            or review.get("commit_id") != head
            or not review.get("submitted_at")
        ):
            continue
        login = review["user"]["login"]
        if not re.fullmatch(r"[A-Za-z0-9-]+", login):
            raise RuntimeError("Invalid reviewer login")
        collaborator = api.get(f"/collaborators/{login}/permission")
        if (collaborator.get("user") or {}).get("id") == reviewer_id and collaborator[
            "permission"
        ] in {"write", "admin"}:
            return {"review_id": review["id"], "reviewer_id": reviewer_id}
    raise RuntimeError(
        "An independent maintainer approval for the current HEAD is required"
    )


def current_merge_pr(
    api: GitHub, number: int, expected: dict[str, str]
) -> dict[str, Any]:
    pr = api.get(f"/pulls/{number}")
    if (
        pr["state"] != "open"
        or pr["draft"]
        or pr["base"]["ref"] != "main"
        or pr["head"]["sha"] != expected["head"]
        or pr["base"]["sha"] != expected["base"]
        or pr.get("merge_commit_sha") != expected["candidate"]
    ):
        raise RuntimeError("PR is no longer ready at the requested revision")
    return pr


def merge_snapshot(
    api: GitHub,
    number: int,
    expected: dict[str, str],
    repository_id: int,
    ledger: Ledger,
    public_key: str,
) -> dict[str, Any]:
    snapshot = report(api, number, include_comments=False)
    require_expected(snapshot, expected)
    if not snapshot["policy_integrity"]:
        raise RuntimeError("Policy-changing PR requires separate review")
    pr = current_merge_pr(api, number, expected)
    blocks = protected_blocks(snapshot, repository_id, ledger, public_key, utc_now())
    if not blocks or any(
        item["admission"] not in {"PASS", "WAIVED"} for item in blocks.values()
    ):
        raise RuntimeError("Protected admission is incomplete")
    if any(
        blocks.get(f"CI/{check}", {}).get("admission") != "PASS"
        for check in NATIVE_REQUIRED_CHECKS
    ):
        raise RuntimeError("Native required checks must have verified passing evidence")
    approval = independent_approval(api, number, expected["head"], pr["user"]["id"])
    return {
        "blocks": blocks,
        "approval": approval,
        "run_attempts": snapshot["run_attempts"],
    }


def definitive_merge_response(response: Any) -> bool:
    return isinstance(response, dict) and type(response.get("merged")) is bool


def merge_admitted(
    api: GitHub,
    number: int,
    expected: dict[str, str],
    repository: str,
    repository_id: int,
    app_id: int,
    ledger: Ledger,
    public_key: str,
    run_id: str,
) -> None:
    ledger.require_resolved_intents(repository_id, number)
    admitted = merge_snapshot(api, number, expected, repository_id, ledger, public_key)
    before_intent = merge_snapshot(
        api, number, expected, repository_id, ledger, public_key
    )
    if before_intent != admitted:
        raise RuntimeError("Admission evidence or approval changed before merge intent")
    intent = {
        "kind": "merge-intent",
        "repository_id": repository_id,
        "pr": number,
        **expected,
        **admitted,
        "prior_ledger_blob": ledger.blob,
        "run_id": run_id,
        "recorded_at": utc_now().isoformat(),
    }
    ledger.append(intent)
    final_ledger = Ledger(api)
    if final_ledger.blob != ledger.blob:
        raise RuntimeError("Admission ledger changed during merge")
    final = merge_snapshot(
        api, number, expected, repository_id, final_ledger, public_key
    )
    if final != admitted:
        raise RuntimeError("Admission evidence or approval changed during merge")
    verify_deployment(api, repository, app_id)
    if Ledger(api).blob != ledger.blob:
        raise RuntimeError("Admission ledger changed during merge")
    pr = current_merge_pr(api, number, expected)
    if (
        independent_approval(api, number, expected["head"], pr["user"]["id"])
        != admitted["approval"]
    ):
        raise RuntimeError("Independent approval changed during merge")
    revision = Revision(expected["head"], expected["base"])
    if (
        run_attempts(latest_runs(api, revision, number, repository_id))
        != admitted["run_attempts"]
    ):
        raise RuntimeError("CI run or attempt changed before merge request")
    now = utc_now()
    if any(
        item["admission"] == "WAIVED" and now >= timestamp(item["waiver_expires_at"])
        for item in admitted["blocks"].values()
    ):
        raise RuntimeError("Signed waiver expired during merge")
    # GitHub enforces the expected HEAD and the native review, CI and scanning gates.
    # The REST merge has no precondition for custom Actions evidence or ledger state.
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
    if not definitive_merge_response(response):
        raise RuntimeError("Ambiguous merge response requires explicit reconciliation")
    if not response["merged"]:
        raise RuntimeError("GitHub refused to merge")


def main() -> None:
    if os.environ.get("GITHUB_REF") != "refs/heads/main":
        raise RuntimeError("Protected controller requires main")
    repository = os.environ["GITHUB_REPOSITORY"]
    api = GitHub(repository, os.environ["CI_APP_TOKEN"])
    repository_id = api.get("")["id"]
    if api.get("/git/ref/heads/main")["object"]["sha"] != os.environ["GITHUB_SHA"]:
        raise RuntimeError("Controller checkout is not the current main")
    app_id = int(os.environ["CI_APP_ID"])
    verify_deployment(api, repository, app_id)
    public_key = os.environ["CI_OWNER_PUBLIC_KEY"]
    if not public_key.strip():
        raise RuntimeError("Owner public key is not configured")
    number = int(os.environ["CI_PR"])
    operation = os.environ["CI_OPERATION"]
    ledger = Ledger(api)
    if operation != "inspect" and os.environ.get("CI_ENABLED") != "true":
        raise RuntimeError("Protected writes are not enabled")
    run_id = os.environ["GITHUB_RUN_ID"]
    if operation == "merge":
        expected = {key: os.environ[f"CI_{key.upper()}"] for key in REVISION_KEYS}
        merge_admitted(
            api,
            number,
            expected,
            repository,
            repository_id,
            app_id,
            ledger,
            public_key,
            run_id,
        )
        return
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
    raise ValueError("Unknown operation")


if __name__ == "__main__":
    main()
