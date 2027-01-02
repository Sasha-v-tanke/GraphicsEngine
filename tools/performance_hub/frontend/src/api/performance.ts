import { ApiError } from './client'

export type Measurement = {
  warmup_seconds: number
  repetitions: number
  min_time_seconds: number
  flags: string[]
}

export type PresetInput = {
  name: string
  description: string
  tags: string[]
  cases: string[]
  build_profile: string
  measurement: Measurement
  build_if_needed: boolean
  workload: string | null
}

export type PresetRevision = { preset_id: string; revision: number }
export type Preset = PresetInput & PresetRevision
export type RunConfig = Omit<PresetInput, 'name' | 'description' | 'tags'> & PresetRevision & {
  schema_version: number
  exact_filter: string
  catalog_version: string
  binary_fingerprint: string
}

type Page<Item> = { items: Item[]; offset: number; limit: number; total: number }
export type JobStatus =
  | 'queued' | 'preparing' | 'building' | 'running' | 'importing'
  | 'completed' | 'failed' | 'cancelled' | 'interrupted' | 'unsupported'
export type Job = {
  id: string
  status: JobStatus
  created_at: string
  kind?: 'measurement' | 'build'
  build_profile?: string | null
  preset_id?: string | null
  revision?: number | null
  run_id?: string | null
  failure?: { step: 'configure' | 'build' | 'execution' | 'import'; message: string } | null
}
export type BuildProfile = { id: string; supported: boolean; build_available: boolean; diagnostic: string | null }
export type CatalogCase = { id: string; name: string; group: string; subsystem?: string | null; parameters: string | null }
export type Catalog = {
  status: 'ready' | 'not_built' | 'stale' | 'unsupported' | 'error'
  cases: CatalogCase[]
  diagnostic: string | null
}
export type RunSummary = {
  run_id: string
  job_id: string | null
  source: string
  status: 'completed'
  started_at: string
  ended_at: string | null
  preset_id: string | null
  revision: number | null
  git_commit: string | null
  build_profile: string | null
  case_count: number
}
export type RunCase = {
  case_key: string
  name: string
  time_source: 'cpu' | 'real' | 'manual'
  outcome: 'measured' | 'skipped' | 'error'
  metrics_truncated: boolean
  metrics: {
    metric_id: string
    value: number
    unit: string
    original_unit?: string | null
    kind: 'sample' | 'aggregate'
    repetition?: number | null
    aggregate_name?: string | null
  }[]
}
export type SavedRun = { summary: RunSummary; config: RunConfig | null; cases: RunCase[]; next_case_cursor: string | null }
export type JobsPage = Page<Job> & { available: boolean }

export type RunHistoryStatus = 'completed' | 'failed' | 'interrupted' | 'cancelled'
export type RunHistoryFilters = {
  started_at?: { from?: string; to?: string }; source?: string; status?: RunHistoryStatus
  preset_id?: string; preset_revision?: number; case?: string; git_branch?: string
  git_revision?: string; git_dirty?: boolean | null; build_profile?: string; machine_name?: string
}
export type RunHistorySummary = {
  run_id: string; job_id: string | null; source: string; status: RunHistoryStatus
  created_at: string | null; started_at: string | null; ended_at: string | null
  preset_id: string | null; revision: number | null; git_branch: string | null
  git_revision: string | null; git_dirty: boolean | null; build_profile: string | null
  machine_name: string | null; os: string | null; architecture: string | null
  compiler: string | null; cpu: string | null; gpu: string | null
  tags: Record<string, string[]> | null; case_count: number
}
export type RunHistoryPage = { items: RunHistorySummary[]; next_cursor: string | null }
type CursorPage<Item> = { items: Item[]; next_cursor: string | null; availability: 'available' | 'absent' }
export type RunHistoryDetail = {
  run_id: string; job_id: string | null; source: string; status: RunHistoryStatus
  created_at: string | null; started_at: string | null; ended_at: string | null
  failure_reason: string | null; config: Record<string, unknown>
  preset: { preset_id: string | null; revision: number | null }
  provenance: Record<string, string | boolean | Record<string, string[]> | null>
  cases: CursorPage<{ case_id: string; outcome: 'measured' | 'skipped' | 'error'; sample_count: number }>
  metrics: CursorPage<{ case_key: string; metric_id: string; group_path: string; unit: string; optimization: string; sample_count: number; minimum: number | null; maximum: number | null; mean: number | null }>
  aggregates: CursorPage<{ case_key: string; metric_id: string; aggregate_name: string; value: number; unit?: string }>
  artifacts: CursorPage<{ artifact_id: string; path: string; type: string; byte_size: number; hash_algorithm: string; content_hash: string; availability: 'available' | 'missing' | 'unsupported' | 'partial' | 'corrupt' }>
}
export type RunCaseSamples = {
  run_id: string; case_id: string; outcome: 'measured' | 'skipped' | 'error'; availability: 'available' | 'absent'
  items: { metric_id: string; group_path: string; unit: string; optimization: string; repetition: number; value: number }[]
  next_cursor: string | null
  aggregates: { items: { metric_id: string; unit: string; aggregate_name: string; value: number }[]; next_cursor: string | null; availability: 'available' | 'absent' }
}


export function jobsEventsUrl(jobId: string) {
  return '/api/v1/jobs/events?' + new URLSearchParams({ job_id: jobId })
}

export class PerformanceApiError extends ApiError {
  constructor(readonly code: string, message: string, status: number) {
    super(message, status)
  }
}

async function request<Result>(path: string, options: RequestInit = {}, version: 1 | 2 = 1): Promise<Result> {
  const headers = new Headers(options.headers)
  headers.set('Accept', 'application/json')
  if (options.body) headers.set('Content-Type', 'application/json')
  const response = await fetch(`/api/v${version}` + path, { ...options, headers })
  if (!response.ok) {
    const body: unknown = await response.json().catch(() => null)
    if (body && typeof body === 'object' && 'error' in body && body.error &&
      typeof body.error === 'object' && 'code' in body.error && typeof body.error.code === 'string' &&
      'message' in body.error && typeof body.error.message === 'string') {
      throw new PerformanceApiError(body.error.code, body.error.message, response.status)
    }
    throw new ApiError(`Запрос завершился ошибкой (${response.status})`, response.status)
  }
  return response.status === 204 ? undefined as Result : response.json()
}

async function readCatalog<Result>(path: string, signal?: AbortSignal): Promise<Result> {
  const retryDelays = [300, 600, 1200, 2400]
  for (let attempt = 0; ; attempt++) {
    signal?.throwIfAborted()
    try {
      return await request<Result>(path, { signal })
    } catch (error) {
      // The runner releases exclusive access shortly after publishing a completed build.
      if (!(error instanceof PerformanceApiError) || error.code !== 'runner_busy' || attempt >= retryDelays.length) throw error
      await new Promise((resolve) => setTimeout(resolve, retryDelays[attempt]))
    }
  }
}

function page(offset: number) {
  return new URLSearchParams({ offset: String(offset), limit: '20' })
}

function jobPath(id: string) { return '/jobs/' + encodeURIComponent(id) }
function presetPath(id: string) { return '/presets/' + encodeURIComponent(id) }
function ifMatch(revision: number) { return { 'If-Match': `"${revision}"` } }

export const performanceApi = {
  buildProfiles: (signal?: AbortSignal) => readCatalog<{ items: BuildProfile[] }>('/build-profiles', signal),
  catalog: (profile: string, signal?: AbortSignal) =>
    readCatalog<Catalog>('/catalog?' + new URLSearchParams({ build_profile: profile }), signal),
  build: (build_profile: string) => request<Job>('/builds', { method: 'POST', body: JSON.stringify({ build_profile }) }),

  listRunsV2: (filters: RunHistoryFilters, sort: string, cursor: string | null, signal?: AbortSignal) => {
    const params = new URLSearchParams({ limit: '20', sort })
    if (Object.keys(filters).length) params.set('filters', JSON.stringify(filters))
    if (cursor) params.set('cursor', cursor)
    return request<RunHistoryPage>('/runs?' + params, { signal }, 2)
  },
  getRunV2: (id: string, cursors: { caseCursor?: string | null; metricCursor?: string | null; aggregateCursor?: string | null; artifactCursor?: string | null } = {}, signal?: AbortSignal) => {
    const params = new URLSearchParams({ case_limit: '20', metric_limit: '100', aggregate_limit: '100', artifact_limit: '10' })
    if (cursors.caseCursor) params.set('case_cursor', cursors.caseCursor)
    if (cursors.metricCursor) params.set('metric_cursor', cursors.metricCursor)
    if (cursors.aggregateCursor) params.set('aggregate_cursor', cursors.aggregateCursor)
    if (cursors.artifactCursor) params.set('artifact_cursor', cursors.artifactCursor)
    return request<RunHistoryDetail>('/runs/' + encodeURIComponent(id) + '?' + params, { signal }, 2)
  },
  getCaseSamplesV2: (id: string, caseId: string, cursor: string | null, signal?: AbortSignal) => {
    const params = new URLSearchParams({ limit: '100', aggregate_limit: '100' })
    if (cursor) params.set('cursor', cursor)
    return request<RunCaseSamples>('/runs/' + encodeURIComponent(id) + '/cases/' + encodeURIComponent(caseId) + '/samples?' + params, { signal }, 2)
  },
  listRuns: (cursor: string | null, signal?: AbortSignal) => request<{ items: RunSummary[]; next_cursor: string | null }>(
    '/runs?' + new URLSearchParams(cursor === null ? { limit: '20' } : { limit: '20', cursor }), { signal }),
  getRun: (id: string, cursor: string | null, signal?: AbortSignal) => request<SavedRun>(
    '/runs/' + encodeURIComponent(id) + '?' +
    new URLSearchParams(cursor === null ? { case_limit: '20' } : { case_limit: '20', case_cursor: cursor }), { signal }),
  listPresets: (offset: number, signal?: AbortSignal) => request<Page<Preset>>('/presets?' + page(offset), { signal }),
  getPreset: (id: string, signal?: AbortSignal) => request<Preset>(presetPath(id), { signal }),
  validatePreset: (input: PresetInput) => request<RunConfig>('/presets/validate', { method: 'POST', body: JSON.stringify(input) }),
  createPreset: (input: PresetInput) => request<Preset>('/presets', { method: 'POST', body: JSON.stringify(input) }),
  updatePreset: ({ preset_id, revision }: PresetRevision, input: PresetInput) =>
    request<Preset>(presetPath(preset_id), { method: 'PUT', headers: ifMatch(revision), body: JSON.stringify(input) }),
  deletePreset: ({ preset_id, revision }: PresetRevision) =>
    request<void>(presetPath(preset_id), { method: 'DELETE', headers: ifMatch(revision) }),
  clonePreset: (id: string) => request<Preset>(presetPath(id) + '/clone', { method: 'POST' }),
  resolvePreset: ({ preset_id, revision }: PresetRevision, signal?: AbortSignal) =>
    request<RunConfig>(presetPath(preset_id) + '/revisions/' + revision + '/resolve', { signal }),
  listJobs: (offset: number, signal?: AbortSignal) => request<JobsPage>('/jobs?' + page(offset) + '&kind=all', { signal }),
  getJob: (id: string, signal?: AbortSignal) => request<Job>(jobPath(id), { signal }),
  startJob: ({ preset_id, revision }: PresetRevision) =>
    request<Job>('/jobs', { method: 'POST', body: JSON.stringify({ preset_id, revision }) }),
  cancelJob: (id: string) => request<Job>(jobPath(id) + '/cancel', { method: 'POST' }),
}
