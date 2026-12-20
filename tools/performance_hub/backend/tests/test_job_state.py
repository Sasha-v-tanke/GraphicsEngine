import pytest

from performance_hub.application.job_state import (
    InvalidJobTransition,
    JobEvent,
    JobState,
    transition_job,
)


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


def test_measurement_retains_running_and_importing_path() -> None:
    state = transition_job(JobState(), JobEvent.START_PREPARING)
    state = transition_job(state, JobEvent.START_RUNNING)
    state = transition_job(state, JobEvent.START_IMPORTING)
    state = transition_job(state, JobEvent.IMPORT_SUCCEEDED)
    assert state.status == "completed"
