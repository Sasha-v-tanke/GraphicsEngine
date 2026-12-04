import json

import pytest

from performance_hub.application.benchmark_report import ReportError, parse_report


def report(rows: list[dict], context: dict | None = None) -> bytes:
    return json.dumps({"context": context or {}, "benchmarks": rows}).encode()


def row(**overrides: object) -> dict:
    result = {
        "name": "BM_Ecs/100",
        "iterations": 10,
        "cpu_time": 2.5,
        "real_time": 3.5,
        "time_unit": "us",
    }
    result.update(overrides)
    return result


def test_repetitions_and_aggregates_remain_separate() -> None:
    rows = [row(cpu_time=value) for value in (2, 4, 6)]
    rows += [row(name="BM_Ecs/100_mean", run_type="aggregate", aggregate_name="mean", cpu_time=4)]
    rows += [
        row(name="BM_Ecs/100_median", run_type="aggregate", aggregate_name="median", cpu_time=4)
    ]
    result = parse_report(report(rows, {"date": "2026-12-04", "git": "abc"}))
    assert len(result.cases) == 1
    cpu_id = next(
        item.metric_id for item in result.descriptors if item.metric_id.endswith("/cpu_time")
    )
    assert [item.value for item in result.samples if item.metric_id == cpu_id] == [2000, 4000, 6000]
    assert [item.repetition for item in result.samples if item.metric_id == cpu_id] == [0, 1, 2]
    assert [
        (item.aggregate_name, item.value) for item in result.aggregates if item.metric_id == cpu_id
    ] == [("mean", 4000), ("median", 4000)]
    assert result.context == {"date": "2026-12-04", "git": "abc"}


def test_metric_direction_identity_and_unknown_counter() -> None:
    result = parse_report(report([row(counters={"Mystery": 8}, bytes_per_second=100, real_time=0)]))
    directions = {item.metric_id.rsplit("/", 1)[-1]: item.direction for item in result.descriptors}
    assert directions == {
        "cpu_time": "minimize",
        "real_time": "minimize",
        "bytes_per_second": "maximize",
        "Mystery": "neutral",
    }
    different_case = parse_report(report([row(name="BM_Ecs/200")]))
    different_source = parse_report(report([row(time_source="real")]))
    assert result.cases[0].case_key != different_case.cases[0].case_key
    assert result.cases[0].case_key != different_source.cases[0].case_key


def test_skipped_and_error_rows_preserve_status() -> None:
    result = parse_report(
        report(
            [
                row(name="one", skipped=True),
                row(name="two", error_occurred=True, error_message="no data"),
            ]
        )
    )
    assert [item.outcome for item in result.cases] == ["skipped", "error"]
    assert result.samples == ()


def test_cv_percentage_is_not_converted_to_nanoseconds() -> None:
    result = parse_report(
        report(
            [
                row(
                    run_type="aggregate",
                    aggregate_name="cv",
                    aggregate_unit="percentage",
                    cpu_time=0.25,
                    real_time=0.5,
                )
            ]
        )
    )
    cpu = next(item for item in result.aggregates if item.metric_id.endswith("/cpu_time.cv"))
    descriptor = next(item for item in result.descriptors if item.metric_id == cpu.metric_id)
    assert (cpu.value, cpu.original_unit, descriptor.unit, descriptor.direction) == (
        0.25,
        "ratio",
        "1",
        "neutral",
    )
    assert descriptor.aggregates == ("cv",)
    assert next(
        item for item in result.descriptors if item.metric_id.endswith("/real_time.cv")
    ).aggregates == ("cv",)


def test_counter_cv_has_ratio_unit_and_neutral_direction() -> None:
    result = parse_report(
        report(
            [
                row(
                    run_type="aggregate",
                    aggregate_name="cv",
                    aggregate_unit="percentage",
                    counters={"custom": 0.3},
                    bytes_per_second=0.1,
                )
            ]
        )
    )
    descriptors = {item.metric_id.rsplit("/", 1)[-1]: item for item in result.descriptors}
    assert (descriptors["custom.cv"].unit, descriptors["custom.cv"].direction) == ("1", "neutral")
    assert (
        descriptors["bytes_per_second.cv"].unit,
        descriptors["bytes_per_second.cv"].direction,
    ) == ("1", "neutral")


def test_explicit_repetition_index_and_duplicate_rejected() -> None:
    first = row(repetition_index=2)
    assert parse_report(report([first])).samples[0].repetition == 2
    with pytest.raises(ReportError, match="Duplicate repetition_index"):
        parse_report(report([first, first]))


@pytest.mark.parametrize(
    "field", ["cpu_time", "real_time", "time_unit", "items_per_second", "custom"]
)
def test_nested_counters_cannot_replace_row_fields(field: str) -> None:
    with pytest.raises(ReportError, match="Counter collides") as error:
        parse_report(report([row(counters={field: 2}, items_per_second=10, custom=1)]))
    assert error.value.code == "invalid_schema"


def test_known_throughput_descriptors_disambiguate_units() -> None:
    result = parse_report(report([row(counters={"items_per_second": 3}, bytes_per_second=12)]))
    metrics = {item.metric_id.rsplit("/", 1)[-1]: item for item in result.descriptors}
    assert (metrics["items_per_second"].unit, metrics["items_per_second"].dimension) == (
        "items/s",
        "item_rate",
    )
    assert (metrics["bytes_per_second"].unit, metrics["bytes_per_second"].dimension) == (
        "bytes/s",
        "data_rate",
    )
    assert (
        metrics["items_per_second"].direction == metrics["bytes_per_second"].direction == "maximize"
    )


@pytest.mark.parametrize(
    "raw, code",
    [
        (b'{"benchmarks": [', "invalid_json"),
        (b'{"benchmarks": {}}', "invalid_schema"),
        (report([row(cpu_time=float("nan"))]), "invalid_json"),
        (report([row(time_unit="days")]), "invalid_schema"),
        (report([row(cpu_time=None)]), "invalid_value"),
        (report([{"name": "incomplete"}]), "invalid_schema"),
        (report([row(counters={"mystery": float("inf")})]), "invalid_json"),
        (report([row(run_type="unknown")]), "invalid_schema"),
        (report([row()], {"json_schema_version": 2}), "invalid_schema"),
        (
            report([row(run_type="aggregate", aggregate_name="mean", aggregate_unit="percentage")]),
            "invalid_schema",
        ),
    ],
)
def test_bad_reports_have_typed_outcome(raw: bytes, code: str) -> None:
    with pytest.raises(ReportError) as error:
        parse_report(raw)
    assert error.value.code == code
