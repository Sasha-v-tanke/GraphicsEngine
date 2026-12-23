import type { JobStatus } from './api/performance'

export const jobStatusLabels = {
  queued: 'В очереди',
  preparing: 'Подготовка',
  building: 'Сборка',
  running: 'Выполняется',
  importing: 'Импорт результатов',
  completed: 'Завершено',
  failed: 'Ошибка',
  cancelled: 'Отменено',
  interrupted: 'Прервано',
  unsupported: 'Не поддерживается',
} satisfies Record<JobStatus, string>
