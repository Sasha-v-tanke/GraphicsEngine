# Run benchmarks in the Performance Hub web UI

Build the repository's `benchmark` preset and the native importer, then build
the frontend and start the loopback service using the
[backend setup instructions](../../backend/README.md). Open
`http://127.0.0.1:8000/run-presets`.

## Prepare a saved preset

1. Select a saved preset. The form shows its build profile, registered case
   names and measurement settings. Use Tab and Space to change the selection.
2. To create another preset from these cases, choose **New from these cases**,
   enter a name and select **Create preset**. To edit the existing preset,
   choose **Save revision**. **Validate** checks the draft against the server's
   current benchmark binary. **Clone saved preset** copies the saved revision.
3. Open **Saved RunConfig** to inspect the immutable snapshot. If the binary
   changed since it was saved, save an updated revision. The browser requires
   a revision with automatic build disabled.

If there are no saved presets yet, the current API supports operator
provisioning through local Swagger UI at `http://127.0.0.1:8000/docs`.
Use the catalog adapter to list names for an already built profile and submit
them to `POST /api/v1/presets` in the `cases` array. Set `build_profile` to the
same profile (for example, `benchmark`).

## Launch and observe a job

1. Choose **Review launch**. The backend validates the saved case selection and
   measurement settings against the current catalog. Check the case list and
   choose **Start benchmark** to enqueue the job.
2. The job link on the Benchmarks page can be reopened or refreshed. Status
   comes from the REST snapshot. The log panel retains a bounded tail per
   stream and labels incomplete history. A completed job can still deliver
   final log lines.
3. Choose **Cancel job** while the job is cancellable. Import publishes the Run
   atomically and cannot be cancelled. **Retry as new job** is available for
   eligible jobs started in this browser tab when the original revision is
   still known.

## Current API coverage

The web API has no catalog discovery, standalone build, or Runs read
endpoints. The operator prepares the binary using the configured CMake
profile. The browser can select cases already present in a saved preset and
launch a validated revision. The runner persists completed Runs, while the
public Job response contains only the Job ID, status and creation time.
