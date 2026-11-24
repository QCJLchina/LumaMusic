import { beforeEach, describe, expect, it } from 'vitest';
import {
    clearLumaEngineClockSample,
    sampleLumaEngineClock,
    setLumaEngineClockSample,
} from '@/services/lumaEngineClock';

// 原生独占引擎的播放时钟：轮询给锚点，帧循环按墙钟外推。这层逻辑一旦错，
// 歌词会整体漂移、或者在每次轮询时回跳一帧，所以几条规则都用用例钉住。
describe('lumaEngineClock', () => {
    beforeEach(() => {
        clearLumaEngineClockSample();
    });

    it('returns null until the first engine sample arrives', () => {
        expect(sampleLumaEngineClock(1000)).toBeNull();
    });

    it('advances with wall time between polls', () => {
        setLumaEngineClockSample(10, 1000);
        expect(sampleLumaEngineClock(1000)).toBeCloseTo(10, 6);
        expect(sampleLumaEngineClock(1250)).toBeCloseTo(10.25, 6);
    });

    it('ignores invalid samples instead of poisoning the clock', () => {
        setLumaEngineClockSample(10, 1000);
        setLumaEngineClockSample(Number.NaN, 1200);
        expect(sampleLumaEngineClock(1200)).toBeCloseTo(10.2, 6);
    });

    it('clamps to the known track duration', () => {
        setLumaEngineClockSample(59.5, 0);
        expect(sampleLumaEngineClock(2000, 60)).toBe(60);
    });

    it('snaps to a real jump (seek / track change) instead of smoothing it', () => {
        setLumaEngineClockSample(120, 0);
        expect(sampleLumaEngineClock(0)).toBeCloseTo(120, 6);
        // 往回拖 30 秒：新锚点必须立刻生效，不能停在旧位置上等它「追上来」。
        setLumaEngineClockSample(90, 100);
        expect(sampleLumaEngineClock(100)).toBeCloseTo(90, 6);
    });

    it('does not step backwards when a poll lands behind the picture (buffer quantisation)', () => {
        // 设备缓冲整块推进：两次轮询之间 played 可能一点没走，采样会暂时落后于外推值。
        setLumaEngineClockSample(10, 0);
        expect(sampleLumaEngineClock(30)).toBeCloseTo(10.03, 6);
        setLumaEngineClockSample(10, 33);
        const held = sampleLumaEngineClock(33);
        expect(held).toBeCloseTo(10.03, 6);
        // 采样真正追上来之后照常前进，不会被上面那次校正永久拖后。
        setLumaEngineClockSample(10.06, 66);
        expect(sampleLumaEngineClock(66)).toBeCloseTo(10.06, 6);
    });

    it('forgets everything on clear (pause / stop / new stream)', () => {
        setLumaEngineClockSample(42, 0);
        clearLumaEngineClockSample();
        expect(sampleLumaEngineClock(500)).toBeNull();
    });
});
