// UploadButton drives createAudio through the mocked app-api (card web-5
// slice 1). Success toasts the new id and emits created so the list can
// refresh; the card's three mapped statuses produce their exact texts;
// offline disables the button with a visible reason.

import { mount } from '@vue/test-utils'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'

import { ApiError } from '@/api/client'

const { createAudio } = vi.hoisted(() => ({
  createAudio: vi.fn<(file: File) => Promise<{ id: string }>>(),
}))

vi.mock('@/api/app-api', () => ({
  useAppApi: () => ({ createAudio }),
}))

// Toast assertions read the call arguments, not the rendered message DOM.
const toast = vi.hoisted(() => vi.fn<(opts: { message: string; type?: string }) => void>())
vi.mock('element-plus', async (importOriginal) => {
  const original = await importOriginal<typeof import('element-plus')>()
  return {
    ...original,
    ElMessage: (opts: unknown) => toast(opts as { message: string; type?: string }),
  }
})

import UploadButton from '@/components/UploadButton.vue'

function toastMessages(): string[] {
  return toast.mock.calls.map((call) => (call[0] as { message: string }).message)
}

async function chooseFile(
  wrapper: ReturnType<typeof mount>,
  name = 'field-recording.m4a',
): Promise<void> {
  const input = wrapper.get('[data-testid="audio-input"]')
  const file = new File([new Uint8Array([1, 2, 3, 4])], name, { type: 'audio/mp4' })
  Object.defineProperty(input.element, 'files', { value: [file], configurable: true })
  await input.trigger('change')
  await new Promise((r) => setTimeout(r, 0))
}

beforeEach(() => {
  createAudio.mockReset()
  toast.mockReset()
})

afterEach(() => {
  vi.restoreAllMocks()
})

describe('UploadButton', () => {
  it('calls createAudio with the chosen file, toasts the id, emits created', async () => {
    createAudio.mockResolvedValue({ id: '01NEWAUDIO' })
    const wrapper = mount(UploadButton)
    await chooseFile(wrapper)

    expect(createAudio).toHaveBeenCalledTimes(1)
    const sent = createAudio.mock.lastCall?.[0]
    expect(sent?.name).toBe('field-recording.m4a')
    expect(toastMessages().some((m) => m.includes('01NEWAUDIO'))).toBe(true)
    expect(wrapper.emitted('created')).toEqual([['01NEWAUDIO']])
  })

  it('maps 413 to "file too large"', async () => {
    createAudio.mockRejectedValue(new ApiError(413, 'too large'))
    const wrapper = mount(UploadButton)
    await chooseFile(wrapper)
    expect(toastMessages()).toContain('file too large')
  })

  it('maps 415 to "unsupported audio format"', async () => {
    createAudio.mockRejectedValue(new ApiError(415, 'bad extension'))
    const wrapper = mount(UploadButton)
    await chooseFile(wrapper)
    expect(toastMessages()).toContain('unsupported audio format')
  })

  it('maps transport failure to "server unreachable"', async () => {
    createAudio.mockRejectedValue(new ApiError(0, 'network'))
    const wrapper = mount(UploadButton)
    await chooseFile(wrapper)
    expect(toastMessages()).toContain('server unreachable')
  })

  it('keeps a generic toast for every other failure', async () => {
    createAudio.mockRejectedValue(new ApiError(500, 'boom'))
    const wrapper = mount(UploadButton)
    await chooseFile(wrapper)
    expect(toastMessages()).toContain('upload failed')
  })

  it('disables the button with a visible reason when offline', () => {
    const wrapper = mount(UploadButton, { props: { offline: true } })
    const button = wrapper.get('[data-testid="upload-button"]')
    expect(button.attributes('disabled')).toBeDefined()
    const hint = wrapper.get('[data-testid="upload-offline-hint"]')
    expect(hint.text()).toContain('offline')
  })

  it('accepts exactly the five audio extensions and stays clickable', async () => {
    const wrapper = mount(UploadButton)
    const input = wrapper.get('[data-testid="audio-input"]')
    expect(input.attributes('accept')).toBe('.m4a,.mp3,.wav,.ogg,.flac')
    expect(input.attributes('type')).toBe('file')

    const button = wrapper.get('[data-testid="upload-button"]')
    expect(button.attributes('disabled')).toBeUndefined()
    // The visible button is the picker: it clicks the hidden input.
    const clickSpy = vi.spyOn(HTMLInputElement.prototype, 'click')
    await button.trigger('click')
    expect(clickSpy).toHaveBeenCalled()
  })
})
