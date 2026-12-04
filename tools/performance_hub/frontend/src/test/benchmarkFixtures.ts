import type { BenchmarkSubsystem } from '../components/BenchmarkLauncher'
import type { JobSummary } from '../components/JobMonitor'

export const benchmarkSubsystems: readonly BenchmarkSubsystem[] = [
  {
    name: 'ECS',
    benchmarks: [{
      name: 'Query entities',
      cases: [
        { id: 'query-64', name: 'ECS_Query/64', arguments: 'entities=64 layout=packed' },
        { id: 'query-128', name: 'ECS_Query/128', arguments: 'entities=128 layout=sparse' },
      ],
    }],
  },
  {
    name: 'Math',
    benchmarks: [{
      name: 'Matrix multiply',
      cases: [{ id: 'matrix-32', name: 'Math_Multiply/32', arguments: 'size=32 layout=packed' }],
    }],
  },
]

export const benchmarkJobs: readonly JobSummary[] = [
  { id: 'job-1', status: 'queued' },
  { id: 'job-2', status: 'preparing' },
  { id: 'job-3', status: 'building' },
  { id: 'job-4', status: 'running' },
  { id: 'job-5', status: 'importing' },
  { id: 'job-6', status: 'completed' },
  { id: 'job-7', status: 'failed', detail: 'Benchmark process exited before producing results.' },
  { id: 'job-8', status: 'cancelled' },
  { id: 'job-9', status: 'interrupted' },
  { id: 'job-10', status: 'unsupported' },
]
