import { useCallback, useState, type FormEvent } from 'react'
import { performanceApi, type Preset, type PresetInput, type RunConfig } from '../api/performance'
import { CatalogPicker, type CaseSelection } from './CatalogPicker'
import { useResource } from '../useResource'
import { Pagination } from './controls'
import { EmptyState, ErrorState, LoadingState, Notice } from './states'

const pageSize = 20

export function RunPresets({ initial, onStarted }: { initial?: CaseSelection; onStarted(id: string): void }) {
  const [page, setPage] = useState(1)
  const [editor, setEditor] = useState(initial ? 'new' : '')
  const loadPresets = useCallback((signal: AbortSignal) => performanceApi.listPresets((page - 1) * pageSize, signal), [page])
  const presets = useResource(loadPresets, 10000)

  function selectPage(nextPage: number) {
    setPage(nextPage)
    setEditor('')
  }

  function onChanged(id: string) {
    if (!id) setPage(1)
    setEditor(id)
    presets.refresh()
  }

  return <section aria-label="Saved run presets">
    <button type="button" onClick={() => setEditor('new')} disabled={editor === 'new'}>New preset</button>
    {presets.loading && <LoadingState label="Loading presets…" />}
    {presets.error && <ErrorState error={presets.error} retry={presets.refresh} />}
    {presets.value && (presets.value.total === 0
      ? <EmptyState title="No saved presets" detail="Choose New preset to select registered benchmark cases." />
      : <>
        <label className="control"><span>Saved preset</span>
          <select value={editor === 'new' ? '' : editor} onChange={(event) => setEditor(event.target.value)}>
            <option value="">Select a preset</option>
            {editor && editor !== 'new' && !presets.value.items.some((preset) => preset.preset_id === editor) &&
              <option value={editor}>Current preset</option>}
            {presets.value.items.map((preset) => <option key={preset.preset_id} value={preset.preset_id}>
              {preset.name} · revision {preset.revision} · {preset.preset_id.slice(0, 8)}
            </option>)}
          </select>
        </label>
        {presets.value.total > pageSize &&
          <Pagination page={page} pageCount={Math.ceil(presets.value.total / pageSize)} onPage={selectPage} />}
      </>)}
    {editor === 'new' && <PresetEditor initial={initial} onStarted={onStarted} onChanged={onChanged} />}
    {editor && editor !== 'new' &&
      <SelectedPreset key={editor} id={editor} onStarted={onStarted} onChanged={onChanged} />}
  </section>
}

function SelectedPreset({ id, onStarted, onChanged }: {
  id: string
  onStarted(id: string): void
  onChanged(id: string): void
}) {
  const loadPreset = useCallback((signal: AbortSignal) => performanceApi.getPreset(id, signal), [id])
  const preset = useResource(loadPreset)
  return <>
    {preset.loading && <LoadingState label="Loading saved preset…" />}
    {preset.error && <ErrorState error={preset.error} retry={preset.refresh} />}
    {preset.value && <PresetEditor key={preset.value.revision} preset={preset.value} onStarted={onStarted} onChanged={(id) => {
      if (id === preset.value?.preset_id) preset.refresh()
      onChanged(id)
    }} reload={preset.refresh} />}
  </>
}

function inputOf({ name, description, tags, cases, build_profile, measurement, build_if_needed, workload }: Preset): PresetInput {
  return { name, description, tags, cases, build_profile, measurement, build_if_needed, workload }
}

function PresetEditor({ preset, initial, onStarted, onChanged, reload }: {
  preset?: Preset
  initial?: CaseSelection
  onStarted(id: string): void
  onChanged(id: string): void
  reload?(): void
}) {
  const [draft, setDraft] = useState<PresetInput>(() => preset ? inputOf(preset) : {
    name: '', description: '', tags: [], cases: initial?.cases ?? [], build_profile: initial?.profile ?? '',
    measurement: { warmup_seconds: 0, repetitions: 1, min_time_seconds: 0.1, flags: [] },
    build_if_needed: false, workload: null,
  })
  const [query, setQuery] = useState('')
  const [selectionReady, setSelectionReady] = useState(false)
  const [pending, setPending] = useState(false)
  const [error, setError] = useState<Error>()
  const [message, setMessage] = useState('')
  const [needsResave, setNeedsResave] = useState(false)
  const [confirmation, setConfirmation] = useState<RunConfig>()
  const loadConfig = useCallback((signal: AbortSignal) => preset ? performanceApi.resolvePreset(preset, signal) : Promise.resolve(undefined), [preset])
  const config = useResource(loadConfig)
  const dirty = !preset || JSON.stringify(draft) !== JSON.stringify(inputOf(preset))
  const canStart = selectionReady && preset && !dirty && config.value && !config.value.build_if_needed && !config.error

  function edit(patch: Partial<PresetInput>) {
    setConfirmation(undefined)
    setMessage('')
    setDraft((current) => ({ ...current, ...patch }))
  }

  async function execute(task: () => Promise<void>) {
    setPending(true)
    setError(undefined)
    setMessage('')
    try {
      await task()
    } catch (reason) {
      setError(reason instanceof Error ? reason : new Error(String(reason)))
    } finally {
      setPending(false)
    }
  }

  function validateDraft(event: FormEvent<HTMLFormElement>) {
    event.preventDefault()
    if (!selectionReady || pending || confirmation) return
    const action = (event.nativeEvent as SubmitEvent).submitter?.getAttribute('value')
    void execute(async () => {
      if (action === 'validate') {
        await performanceApi.validatePreset(draft)
        setMessage('The server validated this selection and measurement configuration.')
        return
      }
      const saved = !preset
        ? await performanceApi.createPreset(draft)
        : await performanceApi.updatePreset(preset, draft)
      onChanged(saved.preset_id)
    })
  }

  function prepareStart() {
    if (!canStart || !config.value) return
    const savedConfig = config.value
    void execute(async () => {
      const current = await performanceApi.validatePreset(draft)
      if (current.catalog_version !== savedConfig.catalog_version ||
        current.binary_fingerprint !== savedConfig.binary_fingerprint ||
        current.exact_filter !== savedConfig.exact_filter) {
        setNeedsResave(true)
        throw new Error('The benchmark build or catalog changed. Save a new preset revision before starting.')
      }
      setConfirmation(savedConfig)
    })
  }

  return <section className="preset-editor" aria-label={!preset ? 'New preset' : 'Edit preset'}>
    <h3>{!preset ? 'New preset' : 'Edit preset'}</h3>
    <form onSubmit={validateDraft}>
      <fieldset disabled={pending || !!confirmation}>
        <legend>Configuration</legend>
        <label className="control"><span>Preset name</span>
          <input required minLength={1} maxLength={120} value={draft.name}
            onChange={(event) => edit({ name: event.target.value })} />
        </label>
        <label className="control"><span>Description</span>
          <textarea maxLength={1000} value={draft.description} onChange={(event) => edit({ description: event.target.value })} />
        </label>
        <CatalogPicker selection={{ profile: draft.build_profile, cases: draft.cases }} query={query} onQueryChange={setQuery}
          onChange={({ profile, cases }) => edit({ build_profile: profile, cases })} onSelectionReady={setSelectionReady} />
        <label className="control"><span>Warm-up seconds</span>
          <input type="number" required min={0} max={3600} step="any" value={Number.isNaN(draft.measurement.warmup_seconds) ? '' : draft.measurement.warmup_seconds}
            onChange={(event) => edit({ measurement: { ...draft.measurement, warmup_seconds: event.target.valueAsNumber } })} />
        </label>
        <label className="control"><span>Repetitions</span>
          <input type="number" required min={1} max={100} value={Number.isNaN(draft.measurement.repetitions) ? '' : draft.measurement.repetitions}
            onChange={(event) => edit({ measurement: { ...draft.measurement, repetitions: event.target.valueAsNumber } })} />
        </label>
        <label className="control"><span>Minimum measurement seconds</span>
          <input type="number" required min={0} max={3600} step="any" value={Number.isNaN(draft.measurement.min_time_seconds) ? '' : draft.measurement.min_time_seconds}
            onChange={(event) => edit({ measurement: { ...draft.measurement, min_time_seconds: event.target.valueAsNumber } })} />
        </label>
        {draft.build_if_needed && <Notice>
          This revision allows rebuilding as part of a run. Disable automatic build and save before starting.
          <button type="button" onClick={() => edit({ build_if_needed: false })}>Disable automatic build</button>
        </Notice>}
        <div className="panel-actions">
          <button type="submit" value="validate" disabled={!selectionReady || !(draft.measurement.min_time_seconds > 0)}>Validate</button>
          <button type="submit" value="save" disabled={(!dirty && !needsResave) || !selectionReady || !(draft.measurement.min_time_seconds > 0)}>
            {!preset ? 'Create preset' : 'Save revision'}
          </button>
        </div>
      </fieldset>
    </form>
    {message && <p role="status">{message}</p>}
    {error && <ErrorState error={error} />}
    {preset && <div className="panel-actions">
      <button type="button" disabled={pending || !!confirmation || dirty}
        onClick={() => void execute(async () => { onChanged((await performanceApi.clonePreset(preset.preset_id)).preset_id) })}>Clone saved preset</button>
      <button type="button" disabled={pending || !!confirmation}
        onClick={() => {
          if (window.confirm(`Delete "${preset.name}" revision ${preset.revision}?`)) {
            void execute(async () => { await performanceApi.deletePreset(preset); onChanged('') })
          }
        }}>Delete saved preset</button>
      {error && <button type="button" disabled={pending} onClick={reload}>Reload saved preset</button>}
    </div>}
    {preset && config.loading && <LoadingState label="Loading saved RunConfig…" />}
    {config.error && <ErrorState error={config.error} retry={config.refresh} />}
    {preset && config.value && <details>
      <summary>Saved RunConfig · revision {preset.revision}</summary>
      <pre className="job-log" tabIndex={0} aria-label="Saved RunConfig">{JSON.stringify(config.value, null, 2)}</pre>
    </details>}
    {preset && <div className="panel-actions">
      <button type="button" disabled={!canStart || pending || !!confirmation} onClick={prepareStart}>Review launch</button>
    </div>}
    {confirmation && <section aria-label="Confirm benchmark launch">
      <h4>Confirm benchmark launch</h4>
      <p>Use saved revision {confirmation.revision} with {confirmation.cases.length} cases.</p>
      <ul>{confirmation.cases.map((name) => <li key={name}>{name}</li>)}</ul>
      <div className="panel-actions">
        <button type="button" disabled={pending} onClick={() => {
          void execute(async () => { onStarted((await performanceApi.startJob(confirmation)).id) })
        }}>Start benchmark</button>
        <button type="button" disabled={pending} onClick={() => setConfirmation(undefined)}>Back to preset</button>
      </div>
    </section>}
  </section>
}
