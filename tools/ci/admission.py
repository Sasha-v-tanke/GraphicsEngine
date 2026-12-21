"""Evaluate CI evidence separately from owner decisions."""

import re
from collections.abc import Iterable, Mapping
from dataclasses import dataclass


@dataclass(frozen=True)
class Revision:
    head: str
    base: str

    def __post_init__(self) -> None:
        for sha in (self.head, self.base):
            if not re.fullmatch(r"[0-9a-f]{40}", sha):
                raise ValueError("Full commit SHA required")


@dataclass(frozen=True)
class Decision:
    revision: Revision
    block: str
    actor_id: int
    reason: str
    operation: str


def evaluate(
    revision: Revision,
    required: Iterable[str],
    evidence: Mapping[str, str],
    decisions: Iterable[Decision],
    owner_id: int,
) -> dict[str, dict[str, str | None]]:
    """Return factual and effective statuses; decisions are ordered audit events."""
    required = tuple(required)
    if not required or len(set(required)) != len(required):
        raise ValueError("Invalid required block inventory")
    overrides = {}
    for decision in decisions:
        if decision.actor_id != owner_id or decision.revision != revision:
            continue
        if decision.block not in required or not decision.reason.strip():
            continue
        if decision.operation == "accept":
            overrides[decision.block] = decision
        elif decision.operation == "revoke":
            overrides.pop(decision.block, None)
    result = {}
    for block in required:
        status = evidence.get(block, "NOT_RUN")
        if status not in {"PASS", "FAIL", "BLOCKED", "NOT_RUN", "RUNNING", "CANCELLED"}:
            raise ValueError("Unknown evidence status")
        decision = overrides.get(block)
        result[block] = {
            "execution": status,
            "admission": "PASS" if status == "PASS" else (
                "WAIVED" if decision else "PENDING"
            ),
            "reason": decision.reason if decision else None,
        }
    return result


def admitted(result: Mapping[str, Mapping[str, str | None]]) -> bool:
    return bool(result) and all(
        block["admission"] in {"PASS", "WAIVED"} for block in result.values()
    )
