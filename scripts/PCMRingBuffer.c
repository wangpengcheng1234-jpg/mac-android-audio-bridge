#include "PCMRingBuffer.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define PCM_RING_FADE_FRAMES 240 // 5 ms at 48 kHz
#define PCM_RING_Q32_ONE UINT64_C(0x100000000)

struct PCMRingBuffer {
    size_t capacity;
    float *left;
    float *right;

    _Atomic size_t targetFrames;
    _Atomic uint64_t readPosition; // Q32 frame index, written by consumer only
    _Atomic uint64_t writePosition; // whole frames, written by producer only
    _Atomic uint64_t readStep; // Q32 frames per output frame
    _Atomic uint32_t state;
    _Atomic float gain;
    _Atomic uint32_t fadeRemaining;
    /// 手机媒体音量对应的用户增益（0~1），渲染线程做平滑，避免调节时的拉链噪声
    _Atomic float userGain;
    float userGainCurrent;

    _Atomic uint64_t receivedPCMBytes;
    _Atomic uint64_t renderedFrames;
    _Atomic uint64_t underflowEvents;
    _Atomic uint64_t underflowFrames;
    _Atomic uint64_t overflowEvents;
    _Atomic uint64_t overflowFrames;
    _Atomic uint64_t rebufferEvents;
};

static uint32_t pcm_ring_load_state(const PCMRingBuffer *ring) {
    return atomic_load_explicit((_Atomic uint32_t *)&ring->state,
                                memory_order_acquire);
}

PCMRingBuffer *pcm_ring_create(size_t capacityFrames) {
    if (capacityFrames < 2) {
        return NULL;
    }
    PCMRingBuffer *ring = calloc(1, sizeof(*ring));
    if (!ring) {
        return NULL;
    }
    ring->capacity = capacityFrames;
    ring->left = calloc(capacityFrames, sizeof(float));
    ring->right = calloc(capacityFrames, sizeof(float));
    if (!ring->left || !ring->right) {
        pcm_ring_destroy(ring);
        return NULL;
    }
    atomic_init(&ring->targetFrames, 0);
    atomic_init(&ring->readPosition, 0);
    atomic_init(&ring->writePosition, 0);
    atomic_init(&ring->readStep, PCM_RING_Q32_ONE);
    atomic_init(&ring->state, PCMRingStatePriming);
    atomic_init(&ring->gain, 0.0f);
    atomic_init(&ring->fadeRemaining, 0);
    atomic_init(&ring->userGain, 0.0f);
    ring->userGainCurrent = 0.0f;
    return ring;
}

void pcm_ring_destroy(PCMRingBuffer *ring) {
    if (!ring) {
        return;
    }
    free(ring->left);
    free(ring->right);
    free(ring);
}

void pcm_ring_reset(PCMRingBuffer *ring) {
    if (!ring) {
        return;
    }
    atomic_store_explicit(&ring->readPosition, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->writePosition, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->readStep, PCM_RING_Q32_ONE,
                          memory_order_relaxed);
    atomic_store_explicit(&ring->state, PCMRingStatePriming,
                          memory_order_release);
    atomic_store_explicit(&ring->gain, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&ring->fadeRemaining, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->receivedPCMBytes, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->renderedFrames, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->underflowEvents, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->underflowFrames, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->overflowEvents, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->overflowFrames, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->rebufferEvents, 0, memory_order_relaxed);
}

void pcm_ring_set_target_frames(PCMRingBuffer *ring, size_t targetFrames) {
    if (!ring) {
        return;
    }
    if (targetFrames > ring->capacity / 2) {
        targetFrames = ring->capacity / 2;
    }
    atomic_store_explicit(&ring->targetFrames, targetFrames,
                          memory_order_release);
}

void pcm_ring_set_consumption_rate_ppm(PCMRingBuffer *ring, int32_t ratePPM) {
    if (!ring) {
        return;
    }
    if (ratePPM < 995000) {
        ratePPM = 995000;
    } else if (ratePPM > 1005000) {
        ratePPM = 1005000;
    }
    uint64_t step = (PCM_RING_Q32_ONE * (uint64_t) ratePPM) / UINT64_C(1000000);
    atomic_store_explicit(&ring->readStep, step, memory_order_release);
}

/// 设置用户增益（0~1，来自手机媒体音量）。只写目标值，平滑在渲染线程里做。
void pcm_ring_set_gain(PCMRingBuffer *ring, float value) {
    if (!ring) {
        return;
    }
    if (!(value >= 0.0f)) {
        value = 0.0f;
    } else if (value > 1.0f) {
        value = 1.0f;
    }
    atomic_store_explicit(&ring->userGain, value, memory_order_relaxed);
}

void pcm_ring_request_stop(PCMRingBuffer *ring) {    if (!ring) {
        return;
    }
    uint32_t state = pcm_ring_load_state(ring);
    if (state == PCMRingStateStopped) {
        return;
    }
    if (state != PCMRingStatePlaying || atomic_load_explicit(&ring->gain,
                                                             memory_order_relaxed) <= 0.0f) {
        atomic_store_explicit(&ring->state, PCMRingStateStopped,
                              memory_order_release);
        return;
    }
    atomic_store_explicit(&ring->fadeRemaining, PCM_RING_FADE_FRAMES,
                          memory_order_relaxed);
    atomic_store_explicit(&ring->state, PCMRingStateStopping,
                          memory_order_release);
}

void pcm_ring_note_received_bytes(PCMRingBuffer *ring, size_t byteCount) {
    if (ring) {
        atomic_fetch_add_explicit(&ring->receivedPCMBytes, byteCount,
                                  memory_order_relaxed);
    }
}

void pcm_ring_note_overflow(PCMRingBuffer *ring, size_t frameCount) {
    if (!ring || frameCount == 0) {
        return;
    }
    atomic_fetch_add_explicit(&ring->overflowEvents, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&ring->overflowFrames, frameCount,
                              memory_order_relaxed);
}

size_t pcm_ring_write_interleaved(PCMRingBuffer *ring, const float *samples,
                                  size_t frameCount) {
    if (!ring || !samples || frameCount == 0 ||
        pcm_ring_load_state(ring) >= PCMRingStateStopping) {
        return 0;
    }
    uint64_t readPosition = atomic_load_explicit(&ring->readPosition,
                                                 memory_order_acquire);
    uint64_t readIndex = readPosition >> 32;
    uint64_t writeIndex = atomic_load_explicit(&ring->writePosition,
                                               memory_order_relaxed);
    uint64_t used = writeIndex - readIndex;
    if (used >= ring->capacity) {
        // 溢出：静默丢弃会让 ring 里留的全是最旧数据，播放内容越来越滞后。
        // 这里丢弃最旧的一半、保留最新数据，水位立刻回落且内容保持实时。
        uint64_t keep = ring->capacity / 2;
        uint64_t newRead = writeIndex > keep ? writeIndex - keep : 0;
        atomic_store_explicit(&ring->readPosition, newRead << 32,
                              memory_order_release);
        atomic_fetch_add_explicit(&ring->overflowEvents, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&ring->overflowFrames,
                                  (size_t) (ring->capacity - keep),
                                  memory_order_relaxed);
        readIndex = newRead;
        used = writeIndex - readIndex;
    }
    size_t available = ring->capacity - (size_t) used;
    size_t count = frameCount < available ? frameCount : available;
    for (size_t i = 0; i < count; ++i) {
        size_t index = (size_t) ((writeIndex + i) % ring->capacity);
        ring->left[index] = samples[i * 2];
        ring->right[index] = samples[i * 2 + 1];
    }
    atomic_store_explicit(&ring->writePosition, writeIndex + count,
                          memory_order_release);
    return count;
}

static void pcm_ring_start_playing(PCMRingBuffer *ring) {
    atomic_store_explicit(&ring->gain, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&ring->fadeRemaining, PCM_RING_FADE_FRAMES,
                          memory_order_relaxed);
    atomic_store_explicit(&ring->state, PCMRingStatePlaying,
                          memory_order_release);
}

uint32_t pcm_ring_render(PCMRingBuffer *ring, float *left, float *right,
                         size_t frameCount) {
    // 返回值语义是「已填充的帧数」。任何提前返回都必须返回 0，
    // 不能返回状态枚举值（Priming=0 侥幸正确，Rebuffering=2 会让调用方误判填了 2 帧）。
    if (!left || !right) {
        return 0;
    }
    memset(left, 0, frameCount * sizeof(float));
    memset(right, 0, frameCount * sizeof(float));
    if (!ring) {
        return 0;
    }

    uint32_t state = pcm_ring_load_state(ring);
    if (state == PCMRingStateStopped) {
        return 0;
    }

    uint64_t writeIndex = atomic_load_explicit(&ring->writePosition,
                                               memory_order_acquire);
    uint64_t readPosition = atomic_load_explicit(&ring->readPosition,
                                                 memory_order_relaxed);
    uint64_t readIndex = readPosition >> 32;
    size_t available = writeIndex > readIndex
                     ? (size_t) (writeIndex - readIndex) : 0;

    if (state == PCMRingStatePriming || state == PCMRingStateRebuffering) {
        size_t target = atomic_load_explicit(&ring->targetFrames,
                                             memory_order_acquire);
        if (state == PCMRingStateRebuffering) {
            // 欠载恢复不该等满整个 target：Buffering 350ms 档位下，
            // 每次网络抖动都会变成 350ms 静音（表现为「每隔几秒断一下」）。
            // 恢复门槛降到 target/3，下限 50 ms、上限不超过 target。
            size_t recover = target / 3;
            if (recover < 2400) {
                recover = 2400;
            }
            if (recover > target) {
                recover = target;
            }
            target = recover;
        }
        if (available < target || available == 0) {
            return 0;
        }
        pcm_ring_start_playing(ring);
        state = PCMRingStatePlaying;
    }

    float gain = atomic_load_explicit(&ring->gain, memory_order_relaxed);
    float userGainTarget = atomic_load_explicit(&ring->userGain, memory_order_relaxed);
    float userGain = ring->userGainCurrent;
    uint32_t fadeRemaining = atomic_load_explicit(&ring->fadeRemaining,
                                                  memory_order_relaxed);
    uint64_t step = atomic_load_explicit(&ring->readStep,
                                         memory_order_acquire);
    size_t produced = 0;

    for (; produced < frameCount; ++produced) {
        readIndex = readPosition >> 32;
        if (readIndex >= writeIndex) {
            if (state == PCMRingStateStopping) {
                gain = 0.0f;
                fadeRemaining = 0;
                state = PCMRingStateStopped;
                atomic_store_explicit(&ring->state, state, memory_order_release);
            } else if (produced > 0) {
                // 欠载：环形缓冲被读空。若就此交给上层，波形会从当前幅度硬切到 0；
                // 下批数据到达后又从 0 硬跳回满幅 —— 两次阶跃都会产生咔哒声。
                // 这里把本次已产出的最后一小段做淡出，并标记下次渲染时淡入，两端都平滑。
                size_t fade = produced < PCM_RING_FADE_FRAMES ? produced
                                                             : PCM_RING_FADE_FRAMES;
                for (size_t i = 0; i < fade; ++i) {
                    // 从满幅线性衰减到 0：i=0 保持原幅度，最后一帧归零。
                    // 之前写成 i/fade（0→1）方向相反，会在段首制造一次归零阶跃。
                    float g = 1.0f - (float) i / (float) fade;
                    size_t idx = produced - fade + i;
                    left[idx] *= g;
                    right[idx] *= g;
                }
                gain = 0.0f;
                fadeRemaining = PCM_RING_FADE_FRAMES;
            }
            break;
        }
        uint64_t nextIndex = readIndex + 1 < writeIndex ? readIndex + 1
                                                       : readIndex;
        size_t index = (size_t) (readIndex % ring->capacity);
        size_t next = (size_t) (nextIndex % ring->capacity);
        float fraction = (float) ((readPosition & UINT64_C(0xffffffff)) /
                                  (double) PCM_RING_Q32_ONE);
        float l = ring->left[index]
                + (ring->left[next] - ring->left[index]) * fraction;
        float r = ring->right[index]
                + (ring->right[next] - ring->right[index]) * fraction;

        if (state == PCMRingStateStopping) {
            if (fadeRemaining > 0) {
                gain -= 1.0f / (float) PCM_RING_FADE_FRAMES;
                --fadeRemaining;
            }
            if (gain <= 0.0f || fadeRemaining == 0) {
                gain = 0.0f;
                state = PCMRingStateStopped;
                atomic_store_explicit(&ring->state, state,
                                      memory_order_release);
                break;
            }
        } else if (fadeRemaining > 0) {
            gain += 1.0f / (float) PCM_RING_FADE_FRAMES;
            if (gain > 1.0f) {
                gain = 1.0f;
            }
            --fadeRemaining;
        }

        left[produced] = l * gain * userGain;
        right[produced] = r * gain * userGain;
        readPosition += step;

        // 约 30 ms 平滑到目标增益（48 kHz 下 1/1440）
        userGain += (userGainTarget - userGain) * (1.0f / 1440.0f);
    }
    ring->userGainCurrent = userGain;

    atomic_store_explicit(&ring->readPosition, readPosition,
                          memory_order_release);
    atomic_store_explicit(&ring->gain, gain, memory_order_relaxed);
    atomic_store_explicit(&ring->fadeRemaining, fadeRemaining,
                          memory_order_relaxed);
    atomic_fetch_add_explicit(&ring->renderedFrames, produced,
                              memory_order_relaxed);

    if (state == PCMRingStatePlaying && produced < frameCount) {
        size_t missing = frameCount - produced;
        atomic_fetch_add_explicit(&ring->underflowEvents, 1,
                                  memory_order_relaxed);
        atomic_fetch_add_explicit(&ring->underflowFrames, missing,
                                  memory_order_relaxed);
        atomic_fetch_add_explicit(&ring->rebufferEvents, 1,
                                  memory_order_relaxed);
        atomic_store_explicit(&ring->readPosition, writeIndex << 32,
                              memory_order_release);
        atomic_store_explicit(&ring->gain, 0.0f, memory_order_relaxed);
        atomic_store_explicit(&ring->fadeRemaining, 0, memory_order_relaxed);
        state = PCMRingStateRebuffering;
        atomic_store_explicit(&ring->state, state, memory_order_release);
    }
    return (uint32_t) produced;
}

size_t pcm_ring_available_frames(const PCMRingBuffer *ring) {
    if (!ring) {
        return 0;
    }
    uint64_t writeIndex = atomic_load_explicit(&ring->writePosition,
                                               memory_order_acquire);
    uint64_t readPosition = atomic_load_explicit(&ring->readPosition,
                                                 memory_order_acquire);
    uint64_t readIndex = readPosition >> 32;
    return writeIndex > readIndex ? (size_t) (writeIndex - readIndex) : 0;
}

PCMRingSnapshot pcm_ring_snapshot(const PCMRingBuffer *ring) {
    PCMRingSnapshot snapshot;
    memset(&snapshot, 0, sizeof(snapshot));
    if (!ring) {
        return snapshot;
    }
    snapshot.receivedPCMBytes = atomic_load_explicit(&ring->receivedPCMBytes,
                                                     memory_order_relaxed);
    snapshot.renderedFrames = atomic_load_explicit(&ring->renderedFrames,
                                                   memory_order_relaxed);
    snapshot.underflowEvents = atomic_load_explicit(&ring->underflowEvents,
                                                    memory_order_relaxed);
    snapshot.underflowFrames = atomic_load_explicit(&ring->underflowFrames,
                                                    memory_order_relaxed);
    snapshot.overflowEvents = atomic_load_explicit(&ring->overflowEvents,
                                                   memory_order_relaxed);
    snapshot.overflowFrames = atomic_load_explicit(&ring->overflowFrames,
                                                   memory_order_relaxed);
    snapshot.rebufferEvents = atomic_load_explicit(&ring->rebufferEvents,
                                                   memory_order_relaxed);
    snapshot.availableFrames = pcm_ring_available_frames(ring);
    snapshot.targetFrames = atomic_load_explicit(&ring->targetFrames,
                                                 memory_order_acquire);
    snapshot.state = pcm_ring_load_state(ring);
    uint64_t step = atomic_load_explicit(&ring->readStep, memory_order_acquire);
    snapshot.consumptionRatePPM = (int32_t) ((step * UINT64_C(1000000)) /
                                             PCM_RING_Q32_ONE);
    return snapshot;
}
