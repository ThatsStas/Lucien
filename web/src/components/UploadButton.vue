<script setup lang="ts">
// Audio upload (card web-5 slice 1): an ElButton that clicks a hidden
// <input type="file">, no ElUpload (card Build 1). The parent's 3 s cursor
// poll surfaces the new row, so success only toasts the id and emits
// `created` for a refresh. Rejections map to the card's three texts;
// everything else gets a generic toast.
import { ref } from 'vue'
import { ElButton, ElMessage } from 'element-plus'

import { useAppApi } from '@/api/app-api'
import { ApiError } from '@/api/client'

const props = defineProps<{ offline?: boolean }>()
const emit = defineEmits<{ created: [id: string] }>()

const api = useAppApi()
const input = ref<HTMLInputElement | null>(null)
const busy = ref(false)

// Backend whitelist lives in internal/api/server.go (415 on anything else);
// the accept list mirrors it so the picker hides hopeless files early.
const ACCEPT = '.m4a,.mp3,.wav,.ogg,.flac'

function pick(): void {
  input.value?.click()
}

function uploadFailureText(err: unknown): string {
  if (err instanceof ApiError) {
    if (err.status === 413) return 'file too large'
    if (err.status === 415) return 'unsupported audio format'
    if (err.status === 0) return 'server unreachable'
  }
  return 'upload failed'
}

async function onFile(event: Event): Promise<void> {
  const el = event.target as HTMLInputElement
  const file = el.files?.[0]
  // Clear before awaiting so picking the same file again fires change.
  el.value = ''
  if (!file || busy.value) return
  busy.value = true
  try {
    const { id } = await api.createAudio(file)
    ElMessage({ message: `uploaded ${id}`, type: 'success' })
    emit('created', id)
  } catch (err) {
    ElMessage({ message: uploadFailureText(err), type: 'error' })
  } finally {
    busy.value = false
  }
}
</script>

<template>
  <span class="upload-control">
    <ElButton
      data-testid="upload-button"
      :disabled="props.offline || busy"
      :title="props.offline ? 'offline: upload disabled while the server is unreachable' : undefined"
      @click="pick"
    >
      {{ busy ? 'Uploading…' : 'Upload audio' }}
    </ElButton>
    <span v-if="props.offline" data-testid="upload-offline-hint" class="upload-hint">
      offline: upload disabled while the server is unreachable
    </span>
    <input
      ref="input"
      data-testid="audio-input"
      type="file"
      :accept="ACCEPT"
      class="upload-input"
      @change="onFile"
    />
  </span>
</template>

<style scoped>
.upload-control {
  display: inline-flex;
  align-items: center;
  gap: 0.5rem;
}
.upload-input {
  display: none;
}
.upload-hint {
  font-size: 0.75rem;
  color: var(--el-text-color-secondary);
}
</style>
