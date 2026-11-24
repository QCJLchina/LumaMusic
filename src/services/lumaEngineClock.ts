// src/services/lumaEngineClock.ts
// Shared high-frequency playback clock anchor for the native LumaAudio engine, extrapolated per frame.

interface LumaEngineClockSample {
    anchorSec: number;
    sampledAtMs: number;
}

/**
 * 两次采样之间差这么多就当成真跳变（seek、切歌、单曲循环回卷），不做任何平滑。
 *
 * 不能取小值：WASAPI 的 `played` 是按整块缓冲推进的（30ms 缓冲就会跳 30ms），
 * 阈值贴着这个台阶走，正常的播放都会被误判成 seek。
 */
const SNAP_THRESHOLD_SEC = 0.25;

let currentSample: LumaEngineClockSample | null = null;
/** 最近一次外推发布出去的位置。只用于「采样落后于画面」时的校正，不参与判断是否 seek。 */
let lastPublishedSec: number | null = null;

/** Updates the engine clock anchor from a native `luma_state()` poll. */
export const setLumaEngineClockSample = (positionSec: number, sampledAtMs: number) => {
    if (!Number.isFinite(positionSec) || !Number.isFinite(sampledAtMs)) return;
    let anchorSec = positionSec;
    if (lastPublishedSec !== null) {
        const drift = positionSec - lastPublishedSec;
        if (Math.abs(drift) >= SNAP_THRESHOLD_SEC) {
            // 位置真跳了：从新位置重新开始，不要拿旧的发布值去校正它。
            lastPublishedSec = null;
        } else if (drift < 0) {
            // 采样落后于画面：这一拍多半只是设备缓冲没推进（整块量化）。把锚点顶到已发布的位置，
            // 等真正追上来的那一次采样自然对齐；否则画面每一拍都会回跳一次。
            anchorSec = lastPublishedSec;
        }
    }
    currentSample = { anchorSec, sampledAtMs };
};

/** Clears the engine clock anchor when paused, stopped, or switching streams. */
export const clearLumaEngineClockSample = () => {
    currentSample = null;
    lastPublishedSec = null;
};

/** Extrapolates the current playback position from the latest engine poll anchor. */
export const sampleLumaEngineClock = (nowMs: number, durationSec?: number): number | null => {
    const sample = currentSample;
    if (!sample) return null;
    const elapsedSec = Math.max(0, (nowMs - sample.sampledAtMs) / 1000);
    let nextSec = sample.anchorSec + elapsedSec;
    if (typeof durationSec === 'number' && Number.isFinite(durationSec) && durationSec > 0) {
        nextSec = Math.min(nextSec, durationSec);
    }
    lastPublishedSec = nextSec;
    return nextSec;
};
