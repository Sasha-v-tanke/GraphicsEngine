# Run benchmarks in the Performance Hub web UI

Build the native importer and frontend, then start the loopback service using
the [backend setup instructions](../../backend/README.md). Open
`http://127.0.0.1:8000/benchmarks`.

1. Choose a supported build profile. If the catalog is missing or stale, choose
   **Собрать бенчмарки**. Watch the build job in Job Monitor. The catalog
   refreshes when the build completes.
2. Use search and the case checkboxes to select registered cases. Choose
   **Создать пресет из выбранных кейсов**, enter a name and measurement settings, and
   select **Создать пресет**. You can also start a new preset from **Пресеты**.
   **Проверить** checks the draft against the current benchmark binary.
3. Open **Сохранённая конфигурация запуска** to inspect the immutable revision. Choose
   **Проверить параметры запуска** and **Запустить бенчмарк**. Launching requires a ready binary
   and a saved revision with automatic build disabled. If the binary changed,
   validate and save a new revision first.
4. Use **Отменить задачу** before import, or **Запустить заново** for a failed or
   cancelled job. Bookmarked job links restore the selected job and a fresh
   log tail after reload. REST reports the job status independently of the
   log stream, so the monitor can still receive final lines after completion.
5. Follow **Детали запуска** on a completed measurement job or open **История запусков** to
   find saved results. Run details show the original revision, registered
   case outcomes and recorded metrics. A standalone build does not publish a Run.


## Run history and selection handoff

Open **История запусков** to browse immutable v2 Run history. Date range, status,
preset, case, Git branch/revision, machine, build profile and source filters are
sent to the server and persisted in the URL. The seven-day shortcut applies a
server-side start-time range; pagination uses opaque signed cursors.

Select distinct Runs across pages (up to ten), then choose **Сравнить выбранные**.
The Compare route preserves selection order in repeated `runId` query parameters.
It is a handoff only and does not calculate comparison values.

Open a Run ID to inspect its immutable configuration, environment provenance,
case summaries, raw repetitions, aggregates, failure reason, and registered
artifacts. Artifact availability is shown explicitly; available artifacts link
to the selected Run's download endpoint.
