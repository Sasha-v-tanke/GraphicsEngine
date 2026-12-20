from dataclasses import dataclass
from enum import StrEnum

from performance_hub.application.jobs import JobKind, JobStatus


class JobEvent(StrEnum):
    START_PREPARING = "start_preparing"
    START_BUILDING = "start_building"
    START_RUNNING = "start_running"
    START_IMPORTING = "start_importing"
    BUILD_SUCCEEDED = "build_succeeded"
    IMPORT_SUCCEEDED = "import_succeeded"
    CANCELLED = "cancelled"
    INTERRUPTED = "interrupted"
    UNSUPPORTED = "unsupported"


class FailureStep(StrEnum):
    CONFIGURE = "configure"
    BUILD = "build"
    EXECUTION = "execution"
    IMPORT = "import"


@dataclass(frozen=True)
class JobFailure:
    step: FailureStep
    message: str


@dataclass(frozen=True)
class JobState:
    status: JobStatus = "queued"
    failure: JobFailure | None = None


class InvalidJobTransition(ValueError):
    pass


_TRANSITIONS: dict[JobStatus, dict[JobEvent, JobStatus]] = {
    "queued": {JobEvent.START_PREPARING: "preparing"},
    "preparing": {
        JobEvent.START_BUILDING: "building",
        JobEvent.START_RUNNING: "running",
        JobEvent.UNSUPPORTED: "unsupported",
    },
    "building": {JobEvent.START_RUNNING: "running"},
    "running": {JobEvent.START_IMPORTING: "importing"},
    "importing": {JobEvent.IMPORT_SUCCEEDED: "completed"},
}

_FAILURE_STEPS: dict[JobStatus, tuple[FailureStep, ...]] = {
    "preparing": (FailureStep.CONFIGURE,),
    "building": (FailureStep.CONFIGURE, FailureStep.BUILD),
    "running": (FailureStep.EXECUTION,),
    "importing": (FailureStep.IMPORT,),
}


def transition_job(
    state: JobState, event: JobEvent | JobFailure, kind: JobKind = "measurement"
) -> JobState:
    """Apply an observed event to a job snapshot.

    Cancellation and interruption events report settled outcomes. A request to
    stop work does not advance the state. Import success means publication has
    completed, so a failed or interrupted import cannot produce Completed.
    """
    transitions = _TRANSITIONS.get(state.status)
    if transitions is None:
        raise InvalidJobTransition(f"Job is already terminal ({state.status})")
    if isinstance(event, JobFailure):
        if event.step not in _FAILURE_STEPS.get(state.status, ()):
            raise InvalidJobTransition(f"{event.step} failure is invalid during {state.status}")
        return JobState("failed", event)
    if event == JobEvent.CANCELLED:
        return JobState("cancelled")
    if event == JobEvent.INTERRUPTED:
        return JobState("interrupted")
    if kind == "build":
        if state.status == "building" and event == JobEvent.BUILD_SUCCEEDED:
            return JobState("completed")
        if event == JobEvent.START_RUNNING:
            raise InvalidJobTransition("Build jobs cannot measure")
    next_status = transitions.get(event)
    if next_status is None:
        raise InvalidJobTransition(f"{event} is invalid during {state.status}")
    return JobState(next_status)
