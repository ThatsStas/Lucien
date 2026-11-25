// usePollNote against a stubbed Api (card web-5 slice 2, FRONTEND-DESIGN.md 9).
// The scheduler and the clock are injected: ticks advance time and fire the
// callback together, so overlap and timeout rules are proven without waiting.

import { mount } from '@vue/test-utils'
import { describe, expect, it, vi } from 'vitest'
import { defineComponent, h } from 'vue'

import type { Api } from '@/api/client'
import type { Note } from '@/api/types'
import { usePollNote, type Scheduler } from '@/composables/usePollNote'

function makeNote(over: Partial<Note> = {}): Note {
  return {
    id: '01AUDIO',
    created: '2026-11-07T10:00:00Z',
    modified: '2026-11-07T12:00:00Z',
    state: 'inbox',
    state_changed_at: '2026-11-07T10:00:00Z',
    tags: [],
    priority: 0,
    source: { kind: 'audio', url: null },
    entries: [{ id: 1, ts: '2026-11-07T10:00:00Z', kind: 'text', text: 'dictation' }],
    processing: {
      step: 'transcribe',
      status: 'running',
      retry_count: 0,
      next_retry_at: null,
      last_error: null,
    },
    remind_at: null,
    defer_until: null,
    dedup: { url_hash: null, content_hash: 'abc', resaved: [] },
    ...over,
  }
}

// Time and ticks move as one: every tick advances the injected clock by the
// interval before firing callbacks, exactly like a real 1 s timer would.
function fakeClock(intervalMs = 1_000) {
  const intervals: Array<{ cb: () => void; ms: number } | undefined> = []
  let nowMs = 0
  const scheduler: Scheduler = {
    setInterval: (cb, ms) => {
      intervals.push({ cb, ms })
      return intervals.length
    },
    clearInterval: (handle) => {
      delete intervals[Number(handle) - 1]
    },
  }
  return {
    scheduler,
    intervals,
    now: () => nowMs,
    tick(n = 1) {
      for (let i = 0; i < n; i++) {
        nowMs += intervalMs
        for (const it of intervals) it?.cb()
      }
    },
    get intervalCount() {
      return intervals.filter(Boolean).length
    },
  }
}

function stubApi(...notes: Array<Note | Error>): {
  api: Api
  getNote: ReturnType<typeof vi.fn<(id: string) => Promise<Note>>>
} {
  const getNote = vi.fn<(id: string) => Promise<Note>>()
  for (const n of notes) {
    if (n instanceof Error) getNote.mockRejectedValueOnce(n)
    else getNote.mockResolvedValueOnce(n)
  }
  const last = notes[notes.length - 1]
  getNote.mockResolvedValue(last instanceof Error || !last ? makeNote() : last)
  return { api: { getNote } as unknown as Api, getNote }
}

interface Probe {
  state: ReturnType<typeof usePollNote>
}

function mountProbe(api: Api, opts: Parameters<typeof usePollNote>[2]) {
  let state: Probe['state'] | null = null
  const Comp = defineComponent({
    setup() {
      state = usePollNote(api, () => '01AUDIO', opts)
      return () => h('div')
    },
  })
  const wrapper = mount(Comp)
  return { wrapper, get state() { return state! } }
}

const settle = () => new Promise((r) => setTimeout(r, 0))

// Card 5's settle rule for audio, the same shape the view will pass.
const running = makeNote()
const settledNote = makeNote({
  processing: { step: 'tag', status: 'pending', retry_count: 0, next_retry_at: null, last_error: null },
})
const isSettled = (n: Note) => n.processing.step !== 'transcribe'

describe('usePollNote', () => {
  it('is inert until start: no interval, no requests', async () => {
    const { api, getNote } = stubApi(running)
    const clock = fakeClock()
    mountProbe(api, { settled: isSettled, scheduler: clock.scheduler, now: clock.now })
    clock.tick(3)
    await settle()
    expect(getNote).not.toHaveBeenCalled()
    expect(clock.intervalCount).toBe(0)
  })

  it('fetches on start and then once per tick until settled', async () => {
    const { api, getNote } = stubApi(running)
    const clock = fakeClock()
    const { state } = mountProbe(api, {
      settled: isSettled,
      scheduler: clock.scheduler,
      now: clock.now,
    })
    state.start()
    await settle()
    expect(getNote).toHaveBeenCalledTimes(1) // immediate fetch on start
    // Settle between ticks: real ticks are a second apart, so the previous
    // fetch has resolved long before the next one (the overlap test below
    // covers the slow-request case).
    for (let i = 0; i < 3; i++) {
      clock.tick()
      await settle()
    }
    expect(getNote).toHaveBeenCalledTimes(4)
    expect(clock.intervals[0]?.ms).toBe(1_000)
    expect(state.polling.value).toBe(true)
    expect(state.timedOut.value).toBe(false)
    expect(state.note.value?.id).toBe('01AUDIO')
  })

  it('stops on settled: timer cleared, timedOut stays false', async () => {
    const { api, getNote } = stubApi(running, running, settledNote)
    const clock = fakeClock()
    const { state } = mountProbe(api, {
      settled: isSettled,
      scheduler: clock.scheduler,
      now: clock.now,
    })
    state.start()
    await settle()
    clock.tick() // second fetch: still running
    await settle()
    clock.tick() // third fetch: settled
    await settle()
    expect(getNote).toHaveBeenCalledTimes(3)
    expect(state.polling.value).toBe(false)
    expect(state.timedOut.value).toBe(false)
    expect(state.note.value?.processing.step).toBe('tag')
    clock.tick(5)
    await settle()
    expect(getNote).toHaveBeenCalledTimes(3) // dead timer fetches nothing
    expect(clock.intervalCount).toBe(0)
  })

  it('never overlaps: ticks while a fetch is pending fetch nothing', async () => {
    const pending: Array<{ resolve: (n: Note) => void }> = []
    const getNote = vi.fn<(id: string) => Promise<Note>>(
      () => new Promise<Note>((resolve) => pending.push({ resolve })),
    )
    const api = { getNote } as unknown as Api
    const clock = fakeClock()
    const { state } = mountProbe(api, {
      settled: isSettled,
      scheduler: clock.scheduler,
      now: clock.now,
    })
    state.start()
    await settle()
    expect(getNote).toHaveBeenCalledTimes(1)
    clock.tick(3) // three ticks with one request still in flight
    await settle()
    expect(getNote).toHaveBeenCalledTimes(1)
    pending[0]!.resolve(running)
    await settle()
    expect(state.note.value?.id).toBe('01AUDIO')
    clock.tick()
    await settle()
    expect(getNote).toHaveBeenCalledTimes(2) // next tick after the resolve
  })

  it('stops at timeoutMs with the last note and timedOut true', async () => {
    const { api, getNote } = stubApi(running)
    const clock = fakeClock()
    const { state } = mountProbe(api, {
      settled: isSettled,
      timeoutMs: 5_000,
      scheduler: clock.scheduler,
      now: clock.now,
    })
    state.start()
    await settle()
    for (let i = 0; i < 10; i++) {
      clock.tick()
      await settle()
    }
    // fetches at t=0..4000, the t=5000 tick hits the deadline and stops.
    expect(getNote).toHaveBeenCalledTimes(5)
    expect(state.timedOut.value).toBe(true)
    expect(state.polling.value).toBe(false)
    expect(state.note.value?.id).toBe('01AUDIO') // last note reported
    expect(clock.intervalCount).toBe(0)
  })

  it('defaults to a 120 s timeout', async () => {
    const { api, getNote } = stubApi(running)
    const clock = fakeClock()
    const { state } = mountProbe(api, {
      settled: isSettled,
      scheduler: clock.scheduler,
      now: clock.now,
    })
    state.start()
    await settle()
    for (let i = 0; i < 119; i++) {
      clock.tick()
      await settle()
    }
    expect(state.timedOut.value).toBe(false)
    clock.tick() // the 120 s tick
    await settle()
    expect(state.timedOut.value).toBe(true)
    expect(getNote).toHaveBeenCalledTimes(120)
  })

  it('stops on unmount', async () => {
    const { api, getNote } = stubApi(running)
    const clock = fakeClock()
    const { wrapper, state } = mountProbe(api, {
      settled: isSettled,
      scheduler: clock.scheduler,
      now: clock.now,
    })
    state.start()
    await settle()
    wrapper.unmount()
    clock.tick(3)
    await settle()
    expect(getNote).toHaveBeenCalledTimes(1)
    expect(state.polling.value).toBe(false)
  })

  it('keeps polling through a failed fetch, holding the last note', async () => {
    const { api, getNote } = stubApi(running, new Error('boom'), settledNote)
    const clock = fakeClock()
    const { state } = mountProbe(api, {
      settled: isSettled,
      scheduler: clock.scheduler,
      now: clock.now,
    })
    state.start()
    await settle()
    expect(state.note.value?.processing.step).toBe('transcribe')
    clock.tick() // rejects; the last good note survives and the poll lives
    await settle()
    expect(state.note.value?.processing.step).toBe('transcribe')
    expect(state.polling.value).toBe(true)
    clock.tick() // settles
    await settle()
    expect(state.note.value?.processing.step).toBe('tag')
    expect(state.polling.value).toBe(false)
    expect(getNote).toHaveBeenCalledTimes(3)
  })
})
