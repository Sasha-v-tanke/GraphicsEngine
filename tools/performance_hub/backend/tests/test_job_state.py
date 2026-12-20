import pytest

from performance_hub.application.job_state import (
    FailureStep,
    InvalidJobTransition,
    JobEvent,
    JobFailure,
    JobState,
    transition_job,
)
from performance_hub.application.jobs import JobStatus

ACTIVE_STATUSES: tuple[JobStatus, ...] = ("queued", "preparing", "building", "running", "importing")


@pytest.mark.parametrize("build_required", [False, True])
def test_job_completes_after_import(build_required: bool) -> None:
    initial = JobState()
    preparing = transition_job(initial, JobEvent.START_PREPARING)
    assert initial.status == "queued"
    assert preparing == JobState("preparing")

    ready_to_run = preparing
    if build_required:
        ready_to_run = transition_job(preparing, JobEvent.START_BUILDING)
        assert ready_to_run == JobState("building")

    running = transition_job(ready_to_run, JobEvent.START_RUNNING)
    assert running == JobState("running")
    importing = transition_job(running, JobEvent.START_IMPORTING)
    assert importing == JobState("importing")
    assert transition_job(importing, JobEvent.IMPORT_SUCCEEDED) == JobState("completed")


@pytest.mark.parametrize("status", ACTIVE_STATUSES)
@pytest.mark.parametrize(
    ("event", "expected"),
    [(JobEvent.CANCELLED, "cancelled"), (JobEvent.INTERRUPTED, "interrupted")],
)
def test_unfinished_jobs_can_end_early(
    status: JobStatus, event: JobEvent, expected: JobStatus
) -> None:
    assert transition_job(JobState(status), event) == JobState(expected)


def test_preparation_can_end_as_unsupported() -> None:
    preparing = transition_job(JobState(), JobEvent.START_PREPARING)
    assert transition_job(preparing, JobEvent.UNSUPPORTED) == JobState("unsupported")


@pytest.mark.parametrize(
    ("status", "step"),
    [
        ("preparing", FailureStep.CONFIGURE),
        ("building", FailureStep.CONFIGURE),
        ("building", FailureStep.BUILD),
        ("running", FailureStep.EXECUTION),
        ("importing", FailureStep.IMPORT),
    ],
)
def test_failures_retain_the_step_and_message(status: JobStatus, step: FailureStep) -> None:
    failure = JobFailure(step, "operation failed")
    state = JobState(status)
    assert transition_job(state, failure) == JobState("failed", failure)
    assert state.failure is None


@pytest.mark.parametrize(
    ("status", "event"),
    [
        ("queued", JobEvent.START_RUNNING),
        ("preparing", JobEvent.START_PREPARING),
        ("preparing", JobEvent.START_IMPORTING),
        ("building", JobEvent.START_PREPARING),
        ("running", JobEvent.START_BUILDING),
        ("running", JobEvent.IMPORT_SUCCEEDED),
        ("running", JobEvent.UNSUPPORTED),
        ("importing", JobEvent.START_RUNNING),
        ("queued", JobFailure(FailureStep.CONFIGURE, "too early")),
        ("preparing", JobFailure(FailureStep.BUILD, "too early")),
        ("building", JobFailure(FailureStep.EXECUTION, "too early")),
        ("running", JobFailure(FailureStep.IMPORT, "too early")),
        ("importing", JobFailure(FailureStep.EXECUTION, "too late")),
    ],
)
def test_out_of_order_events_are_rejected(status: JobStatus, event: JobEvent | JobFailure) -> None:
    state = JobState(status)
    with pytest.raises(InvalidJobTransition, match=status):
        transition_job(state, event)
    assert state == JobState(status)


@pytest.mark.parametrize(
    "state",
    [
        JobState("completed"),
        JobState("failed", JobFailure(FailureStep.EXECUTION, "process exited")),
        JobState("cancelled"),
        JobState("interrupted"),
        JobState("unsupported"),
    ],
)
def test_terminal_outcomes_reject_every_event(state: JobState) -> None:
    for event in JobEvent:
        with pytest.raises(InvalidJobTransition, match="already terminal"):
            transition_job(state, event)
    with pytest.raises(InvalidJobTransition, match="already terminal"):
        transition_job(state, JobFailure(FailureStep.IMPORT, "late failure"))


def test_build_transition_path_completes_without_measurement_or_import() -> None:
    state = transition_job(JobState(), JobEvent.START_PREPARING, "build")
    assert state.status == "preparing"
    state = transition_job(state, JobEvent.START_BUILDING, "build")
    assert state.status == "building"
    state = transition_job(state, JobEvent.BUILD_SUCCEEDED, "build")
    assert state.status == "completed"
    with pytest.raises(InvalidJobTransition):
        transition_job(state, JobEvent.START_RUNNING, "build")
    with pytest.raises(InvalidJobTransition):
        transition_job(state, JobEvent.IMPORT_SUCCEEDED, "build")


@pytest.mark.parametrize(
    ("state", "event"),
    [
        (JobState(), JobEvent.BUILD_SUCCEEDED),
        (JobState("preparing"), JobEvent.BUILD_SUCCEEDED),
        (JobState("building"), JobEvent.START_IMPORTING),
        (JobState("building"), JobEvent.START_RUNNING),
        (JobState("completed"), JobEvent.CANCELLED),
    ],
)
def test_build_rejects_invalid_transitions(state: JobState, event: JobEvent) -> None:
    with pytest.raises(InvalidJobTransition):
        transition_job(state, event, "build")


@pytest.mark.parametrize("state", [JobState(), JobState("preparing"), JobState("building")])
def test_build_can_settle_as_cancelled(state: JobState) -> None:
    assert transition_job(state, JobEvent.CANCELLED, "build").status == "cancelled"
