// One-second note poll (FRONTEND-DESIGN.md 9, card web-5 slice 2). Callers
// own the settle rule; the loop just stops on settled, on timeoutMs, and on
// unmount, and never lets two getNote requests overlap: a tick that arrives
// while a fetch is in flight is skipped, not queued. Scheduler and clock are
// injected so unit tests advance time instead of waiting on timers.

import { onUnmounted, ref } from 'vue'

import type { Api } from '@/api/client'
import type { Note } from '@/api/types'

export interface Scheduler {
  setInterval(callback: () => void, ms: number): unknown
  clearInterval(handle: unknown): void
}

export interface UsePollNoteOptions {
  // The loop stops the first time this returns true for a fetched note.
  settled: (note: Note) => boolean
  timeoutMs?: number
  intervalMs?: number
  scheduler?: Scheduler
  now?: () => number
}

const DEFAULT_INTERVAL_MS = 1_000
const DEFAULT_TIMEOUT_MS = 120_000

export function usePollNote(api: Api, getId: () => string, opts: UsePollNoteOptions) {
  const scheduler: Scheduler = opts.scheduler ?? globalThis
  const now = opts.now ?? (() => Date.now())
  const intervalMs = opts.intervalMs ?? DEFAULT_INTERVAL_MS
  const timeoutMs = opts.timeoutMs ?? DEFAULT_TIMEOUT_MS

  // The last note successfully fetched; on timeout this is what callers read.
  const note = ref<Note | null>(null)
  const timedOut = ref(false)
  const polling = ref(false)

  let handle: unknown = null
  let inFlight = false
  let deadline = 0

  function stop(): void {
    polling.value = false
    if (handle !== null) {
      scheduler.clearInterval(handle)
      handle = null
    }
  }

  async function fetchOnce(): Promise<void> {
    if (inFlight || !polling.value) return
    inFlight = true
    try {
      const fresh = await api.getNote(getId())
      note.value = fresh
      // A stop during the flight (timeout, unmount) must not resurrect it.
      if (polling.value && opts.settled(fresh)) stop()
    } catch {
      // A blip keeps the last-known note on screen; the next tick retries.
    } finally {
      inFlight = false
    }
  }

  function tick(): void {
    if (!polling.value) return
    if (now() >= deadline) {
      timedOut.value = true
      stop()
      return
    }
    void fetchOnce()
  }

  // Idempotent while running; a fresh start re-arms the timeout and fires
  // the first fetch immediately so the first update lands a second early.
  function start(): void {
    if (polling.value) return
    timedOut.value = false
    polling.value = true
    deadline = now() + timeoutMs
    handle = scheduler.setInterval(tick, intervalMs)
    void fetchOnce()
  }

  onUnmounted(stop)

  return { note, timedOut, polling, start, stop }
}
