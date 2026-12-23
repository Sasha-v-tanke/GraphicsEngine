import { useId, type ReactNode } from 'react'

import { PerformanceApiError } from '../api/performance'

const errorLabels = new Map([
  ['revision_required', 'Необходимо указать ревизию пресета.'],
  ['invalid_revision', 'Недопустимая ревизия пресета.'],
  ['revision_conflict', 'Ревизия пресета изменилась. Обновите данные.'],
  ['preset_not_found', 'Пресет не найден.'],
  ['preset_revision_not_found', 'Ревизия пресета не найдена.'],
  ['starter_preset_unbound', 'Для стартового пресета необходимо собрать бенчмарки.'],
  ['invalid_selection', 'Недопустимый профиль или набор кейсов.'],
  ['invalid_tags', 'Теги должны быть непустыми и уникальными.'],
  ['unsupported_flags', 'Дополнительные флаги бенчмарков не поддерживаются.'],
  ['unsupported_workload', 'Версионированные нагрузки недоступны.'],
  ['catalog_not_ready', 'Выбранная сборка бенчмарков не готова.'],
  ['catalog_unavailable', 'Каталог бенчмарков недоступен.'],
  ['runner_unavailable', 'Runner бенчмарков недоступен.'],
  ['runner_busy', 'Runner бенчмарков занят.'],
  ['events_unavailable', 'Подключение к событиям недоступно.'],
  ['job_not_found', 'Задача не найдена.'],
  ['job_importing', 'Задача сохраняет результат.'],
  ['storage_unavailable', 'Хранилище запусков недоступно.'],
  ['run_not_found', 'Запуск не найден.'],
  ['validation_error', 'Недопустимые параметры запроса.'],
  ['internal_error', 'Внутренняя ошибка сервера.'],
])

export function LoadingState({ label = 'Загрузка…' }: { label?: string }) {
  return <p className="state" role="status">{label}</p>
}

export function EmptyState({ title, detail }: { title: string; detail: string }) {
  const titleId = useId()
  return <section className="state" aria-labelledby={titleId}><h2 id={titleId}>{title}</h2><p>{detail}</p></section>
}

export function ErrorState({ error, retry }: { error: Error; retry?: () => void }) {
  const label = error instanceof PerformanceApiError
    ? errorLabels.get(error.code) ?? (/^http_[45]\d{2}$/.test(error.code) && error.code === `http_${error.status}`
      ? 'Сервер отклонил запрос.' : undefined)
    : undefined
  return <section className="state error" role="alert"><h2>Не удалось загрузить данные</h2><p>{label ?? error.message}</p>{label && <Diagnostic detail={error.message} />}{retry && <button type="button" onClick={retry}>Повторить</button>}</section>
}

export function Notice({ children }: { children: ReactNode }) {
  return <p className="notice">{children}</p>
}

export function Diagnostic({ detail }: { detail?: string | null }) {
  return detail ? <details><summary>Диагностика</summary><p>{detail}</p></details> : null
}
