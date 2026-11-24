const fs = require('fs');
const path = require('path');
const os = require('os');
const crypto = require('crypto');
const http = require('http');
const https = require('https');

// electron/lumaAudioHost.cjs
// Native high-performance audio engine bridge for LumaMusic v2 (C++ / BASS / ASIO / DSD).
// Loads LumaAudio.dll through koffi in the Electron main process.

let bound = null;
let initialized = false;


function resolveAudioBinDir() {
    const candidates = [
        // Packaged layout: extraResources puts audio-bin under the real resources dir.
        // The copies under electron/ land inside app.asar, which LoadLibrary cannot read.
        process.resourcesPath ? path.join(process.resourcesPath, 'audio-bin', 'win-x64') : null,
        path.join(__dirname, 'resources', 'audio-bin', 'win-x64'),
        path.join(__dirname, '..', 'electron', 'resources', 'audio-bin', 'win-x64'),
        'D:\\soft\\lumamusic\\build\\native-bin',
    ].filter(Boolean);
    for (const dir of candidates) {
        if (fs.existsSync(path.join(dir, 'LumaAudio.dll'))) {
            return dir;
        }
    }
    return null;
}

function ensureLoaded() {
    if (bound) return bound;
    if (process.platform !== 'win32') {
        throw new Error('LumaAudio native engine is currently supported on Windows only.');
    }

    const binDir = resolveAudioBinDir();
    if (!binDir) {
        throw new Error('LumaAudio native binaries not found. Ensure LumaAudio.dll is deployed.');
    }

    // Add binDir to PATH so Windows DLL loader resolves bass.dll, bassasio.dll, etc.
    if (!process.env.PATH.includes(binDir)) {
        process.env.PATH = `${binDir};${process.env.PATH}`;
    }

    const koffi = require('koffi');
    const dllPath = path.join(binDir, 'LumaAudio.dll');
    const lib = koffi.load(dllPath);

    // A missing symbol throws here, and `bound` is shared by every call below - so binding an
    // optional export unconditionally would let one older DLL disable the whole engine rather
    // than just the feature that needs it. Optional exports degrade to null instead.
    const optional = (signature) => {
        try { return lib.func(signature); } catch { return null; }
    };

    bound = {
        binDir,
        luma_init: lib.func('int luma_init(const char16_t* directory)'),
        luma_devices: lib.func('const char* luma_devices()'),
        luma_error: lib.func('const char* luma_error()'),
        luma_state: lib.func('const char* luma_state()'),
        // Added for the visualiser. A DLL built before it exists ships without it; getSpectrum()
        // then reports "no frame" and the visualiser keeps whatever the web analyser gives it.
        luma_spectrum: optional('const char* luma_spectrum()'),
        luma_stream_create: optional('uint32_t luma_stream_create(double expectedLength)'),
        luma_stream_push: optional('int luma_stream_push(uint32_t streamId, uint8_t* data, uint32_t length)'),
        luma_stream_push_at: optional('int luma_stream_push_at(uint32_t streamId, double offset, uint8_t* data, uint32_t length)'),
        luma_stream_finish: optional('void luma_stream_finish(uint32_t streamId)'),
        luma_stream_fail: optional('void luma_stream_fail(uint32_t streamId, const char* error)'),
        luma_stream_abort: optional('void luma_stream_abort(uint32_t streamId)'),
        luma_stream_take_range_request: optional('const char* luma_stream_take_range_request(uint32_t streamId)'),
        luma_stream_mark_range_unsupported: optional('void luma_stream_mark_range_unsupported(uint32_t streamId)'),
        // 已下载未消费的字节数，用来给 HTTP 响应做背压。旧 DLL 没有这个导出时报 0（不暂停）。
        luma_stream_backlog: optional('double luma_stream_backlog(uint32_t streamId)'),
        luma_open: lib.func('int luma_open(const char16_t* file, int track, int backend, int device, int mode, int pcmRate, int forceRate, int downmix, const int* map, float volume, double position, double limit, float gainLinear, double cueStart, double fadeIn)'),
        luma_open_stream: optional('int luma_open_stream(uint32_t streamId, int backend, int device, int mode, int pcmRate, int forceRate, int downmix, const int* map, float volume, double position, double limit, float gainLinear, double cueStart, double fadeIn, char* errBuf, int errCap)'),
        luma_pause: lib.func('int luma_pause(int pause)'),
        luma_fade: lib.func('int luma_fade(float target, double seconds)'),
        luma_fade_wait: lib.func('int luma_fade_wait(float target, double seconds)'),
        luma_seek: lib.func('int luma_seek(double position)'),
        luma_stop: lib.func('void luma_stop()'),
        luma_volume: lib.func('void luma_volume(float v)'),
        luma_shutdown: lib.func('void luma_shutdown()'),
    };

    const ok = bound.luma_init(binDir);
    if (!ok) {
        const err = bound.luma_error() || 'Initialization failed';
        bound = null;
        throw new Error(`Failed to initialize LumaAudio engine: ${err}`);
    }
    initialized = true;
    console.log('[LumaAudioHost] Native engine initialized from', binDir);
    return bound;
}

const STREAM_DIR = path.join(os.tmpdir(), 'lumamusic-luma-stream');
const STREAM_CACHE_LIMIT_BYTES = 2 * 1024 * 1024 * 1024;
// 正在写的下载：同一地址的并发请求共用一次下载，不同地址互不影响。
const pendingStreams = new Map();
// 没有频谱帧时返回的共享空值，避免每帧分配一个新的空数组。
const EMPTY_BINS = new Uint8Array(0);

let openGeneration = 0;
// 拖进度条时只认最新一次 seek；旧的在原生侧排队只会把设备锁占满。
let seekGeneration = 0;
let activeStreamSession = null;

// 连上之后等响应头的上限。没有它，服务器接了连接却不发数据时 open() 会永远挂着——
// 而渲染进程要等 open 有结果才启动网页那一路，等于整首歌既没声音也没有错误提示。
const STREAM_CONNECT_TIMEOUT_MS = 15000;
// 整首下载（渐进不可用时的回退路径）读空闲上限：30 秒没有一个字节就当连接已死。
const STREAM_IDLE_TIMEOUT_MS = 30000;
// 按需 Range 片段的上限：卡住时让 C++ 退回「顺序下载」而不是一直挂着。
const RANGE_TIMEOUT_MS = 20000;

function decodeCStr(buf) {
    if (!buf) return '';
    const end = buf.indexOf(0);
    return buf.toString('utf8', 0, end >= 0 ? end : buf.length);
}

function canStreamProgressively(api) {
    return Boolean(
        api.luma_stream_create &&
        api.luma_stream_push &&
        api.luma_stream_push_at &&
        api.luma_stream_finish &&
        api.luma_stream_fail &&
        api.luma_stream_abort &&
        api.luma_stream_take_range_request &&
        api.luma_stream_mark_range_unsupported &&
        api.luma_open_stream
    );
}

function isRemoteDsdUrl(rawUrl) {
    // 平台 CDN 常把文件名放在查询参数里（...?file=x.dsf），只看 pathname 会漏判，
    // 于是 DSF 会被当 PCM 走渐进流，BASS 解不出来还会静默降级。
    const lower = String(rawUrl || '').toLowerCase();
    return /\.(dsf|dff|iso)(?:$|[?#&])/.test(lower);
}

function cachePathForUrl(url) {
    const hash = crypto.createHash('md5').update(url).digest('hex');
    return path.join(STREAM_DIR, `luma_stream_${hash}.audio`);
}

function getCachedStreamFile(url) {
    const tempPath = cachePathForUrl(url);
    if (!fs.existsSync(tempPath)) return null;
    try {
        const stat = fs.statSync(tempPath);
        const ageMs = Date.now() - stat.mtimeMs;
        if (stat.size > 0 && ageMs < 10 * 60 * 1000) {
            touchStagedFile(tempPath);
            return tempPath;
        }
        fs.unlinkSync(tempPath);
    } catch {}
    return null;
}

function abortActiveStreamSession() {
    if (!activeStreamSession) return;
    const session = activeStreamSession;
    activeStreamSession = null;
    session.abort();
}

function fetchHttpStreamResponse(url, headers, isCancelled, redirectsLeft = 5) {
    return new Promise((resolve, reject) => {
        if (isCancelled()) {
            reject(Object.assign(new Error('superseded'), { superseded: true }));
            return;
        }
        const client = url.startsWith('https:') ? https : http;
        const req = client.get(url, { headers: { 'User-Agent': 'Mozilla/5.0', ...(headers || {}) } }, (res) => {
            // 响应头到手，连接阶段就算成功；后面的 body 可能被背压暂停很久，不能留空闲超时。
            req.setTimeout(0);
            if (isCancelled()) {
                res.destroy();
                reject(Object.assign(new Error('superseded'), { superseded: true }));
                return;
            }
            if (res.statusCode && res.statusCode >= 300 && res.statusCode < 400 && res.headers.location) {
                res.resume();
                if (redirectsLeft <= 0) {
                    reject(new Error('Too many redirects while streaming online audio'));
                    return;
                }
                const nextUrl = new URL(res.headers.location, url).toString();
                resolve(fetchHttpStreamResponse(nextUrl, headers, isCancelled, redirectsLeft - 1));
                return;
            }
            if (res.statusCode !== 200) {
                res.resume();
                reject(new Error(`Failed to stream online audio: HTTP ${res.statusCode}`));
                return;
            }
            resolve({ req, res, finalUrl: url });
        });
        req.on('error', (error) => reject(error));
        // 连上却没响应头：15 秒后放弃，别让整次 open 悬在那里。
        req.setTimeout(STREAM_CONNECT_TIMEOUT_MS, () => {
            req.destroy(new Error('连接流媒体超时（服务器无响应）'));
        });
    });
}

function parseContentRangeStart(headerValue, fallbackOffset) {
    if (typeof headerValue !== 'string') return fallbackOffset;
    const match = /^bytes\s+(\d+)-/i.exec(headerValue.trim());
    if (!match) return fallbackOffset;
    const parsed = Number(match[1]);
    return Number.isFinite(parsed) ? parsed : fallbackOffset;
}

/** Records a staged file so the LRU sweep knows it is in use. */
function touchStagedFile(file) {
    try { const now = new Date(); fs.utimesSync(file, now, now); } catch {}
}

/** Drops the oldest stream files once the cache directory is over its budget. */
function pruneStreamCache() {
    try {
        const entries = fs.readdirSync(STREAM_DIR)
            .map(name => path.join(STREAM_DIR, name))
            .map(file => ({ file, stat: fs.statSync(file) }))
            .sort((a, b) => a.stat.mtimeMs - b.stat.mtimeMs);
        let total = entries.reduce((sum, entry) => sum + entry.stat.size, 0);
        for (const entry of entries) {
            if (total <= STREAM_CACHE_LIMIT_BYTES) break;
            try { fs.unlinkSync(entry.file); total -= entry.stat.size; } catch {}
        }
    } catch {}
}

/**
 * Downloads a remote audio URL to a cache file so BASS can decode it.
 *
 * Keyed on the address, but a hit is only trusted while the file is young enough:
 * platform CDN links expire, and a stale one decodes as garbage rather than failing loudly.
 */
function downloadRemoteAudioToTemp(url, headers = null) {
    const hash = crypto.createHash('md5').update(url).digest('hex');
    const tempPath = path.join(STREAM_DIR, `luma_stream_${hash}.audio`);

    if (fs.existsSync(tempPath)) {
        const ageMs = Date.now() - fs.statSync(tempPath).mtimeMs;
        if (fs.statSync(tempPath).size > 0 && ageMs < 10 * 60 * 1000) {
            touchStagedFile(tempPath);
            return Promise.resolve(tempPath);
        }
        try { fs.unlinkSync(tempPath); } catch {}
    }

    if (pendingStreams.has(url)) return pendingStreams.get(url);

    const download = new Promise((resolve, reject) => {
        fs.mkdirSync(STREAM_DIR, { recursive: true });
        const partial = `${tempPath}.${process.pid}.part`;
        const fileStream = fs.createWriteStream(partial);
        const client = url.startsWith('https:') ? https : http;
        const request = client.get(url, { headers: { 'User-Agent': 'Mozilla/5.0', ...(headers || {}) } }, (res) => {
            if (res.statusCode && res.statusCode >= 300 && res.statusCode < 400 && res.headers.location) {
                fileStream.close();
                try { fs.unlinkSync(partial); } catch {}
                resolve(downloadRemoteAudioToTemp(new URL(res.headers.location, url).toString(), headers));
                return;
            }
            if (res.statusCode !== 200) {
                fileStream.close();
                try { fs.unlinkSync(partial); } catch {}
                reject(new Error(`Failed to stream online audio: HTTP ${res.statusCode}`));
                return;
            }
            res.pipe(fileStream);
            fileStream.on('finish', () => {
                fileStream.close(() => {
                    try {
                        fs.renameSync(partial, tempPath);
                        pruneStreamCache();
                        resolve(tempPath);
                    } catch (error) {
                        reject(error);
                    }
                });
            });
        });
        request.on('error', (error) => {
            fileStream.close();
            try { fs.unlinkSync(partial); } catch {}
            reject(error);
        });
        // 没有超时的话，CDN 接上连接却不发数据会让 open() 永远等着（网页那一路也不会启动）。
        // 这个路径没有背压，所以用「读空闲」超时是安全的。
        request.setTimeout(STREAM_IDLE_TIMEOUT_MS, () => {
            request.destroy(new Error('下载流媒体超时（长时间没有数据）'));
        });
    }).finally(() => pendingStreams.delete(url));

    pendingStreams.set(url, download);
    return download;
}

const lumaAudioHost = {
    isAvailable() {
        return process.platform === 'win32';
    },

    init() {
        try {
            // 真正的初始化在 ensureLoaded 里完成（只做一次，且通常在首次 open 之前）。
            ensureLoaded();
            return Promise.resolve({ ok: true });
        } catch (error) {
            console.error('[LumaAudioHost] Init failed:', error);
            return Promise.resolve({ ok: false, error: error.message });
        }
    },

    async getDevices() {
        try {
            const api = ensureLoaded();
            // 设备枚举同样要拿生命周期锁：同步调用会在大文件开启期间冻住整个主进程。
            const raw = await new Promise((resolve, reject) => {
                api.luma_devices.async((error, result) => (error ? reject(error) : resolve(result)));
            });
            const list = JSON.parse(raw || '[]');
            return { ok: true, devices: list };
        } catch (error) {
            return { ok: false, error: error.message, devices: [] };
        }
    },

    async open(params) {
        const gen = ++openGeneration;
        abortActiveStreamSession();
        try {
            const api = ensureLoaded();
            let filePath = params.file;
            const track = params.track || 1;
            const backend = params.backend !== undefined ? params.backend : 1; // 1: WASAPI exclusive by default
            const device = params.device !== undefined ? params.device : -1;
            const mode = params.mode !== undefined ? params.mode : 0; // 0: PCM, 1: DoP, 2: Native DSD
            const pcmRate = params.pcmRate || 176400;
            const forceRate = params.forceRate || 0;
            const downmix = params.downmix ? 1 : 0;
            const map = params.map && params.map.length === 8 ? params.map : null;
            const volume = params.volume !== undefined ? params.volume : 0.8;
            const position = params.position || 0.0;
            const limit = params.limit || 0.0;
            const gainLinear = params.gainLinear || 1.0;
            const cueStart = params.cueStart || 0.0;
            const fadeIn = params.fadeIn !== undefined ? params.fadeIn : 0.0;

            const isRemoteHttp = typeof filePath === 'string' && (filePath.startsWith('http://') || filePath.startsWith('https://'));
            if (isRemoteHttp) {
                const cached = getCachedStreamFile(filePath);
                if (cached) {
                    filePath = cached;
                } else if (!isRemoteDsdUrl(filePath) && canStreamProgressively(api)) {
                    return await this.openProgressiveStream(api, filePath, params.headers || null, gen, {
                        backend, device, mode, pcmRate, forceRate, downmix, map,
                        volume, position, limit, gainLinear, cueStart, fadeIn,
                    });
                } else {
                    filePath = await downloadRemoteAudioToTemp(filePath, params.headers);
                    if (gen !== openGeneration) return { ok: false, superseded: true };
                }
            }

            if (gen !== openGeneration) return { ok: false, superseded: true };

            const ok = await new Promise((resolve, reject) => {
                api.luma_open.async(
                    filePath, track, backend, device, mode,
                    pcmRate, forceRate, downmix, map,
                    volume, position, limit, gainLinear, cueStart, fadeIn,
                    (error, result) => (error ? reject(error) : resolve(result))
                );
            });

            if (gen !== openGeneration) return { ok: false, superseded: true };

            if (!ok) {
                const err = api.luma_error() || 'Failed to open audio';
                console.warn('[LumaAudio] open failed:', err);
                return { ok: false, error: err };
            }
            const state = JSON.parse(api.luma_state() || '{}');
            console.log('[LumaAudio] opened:', {
                backend: state.backend,
                rate: state.rate,
                channels: state.channels,
                deviceBits: state.deviceBits,
            });
            return { ok: true };
        } catch (error) {
            if (error?.superseded || gen !== openGeneration) {
                return { ok: false, superseded: true };
            }
            return { ok: false, error: error.message };
        }
    },

    async openProgressiveStream(api, url, headers, gen, opts) {
        const isCancelled = () => gen !== openGeneration;
        const { req, res, finalUrl } = await fetchHttpStreamResponse(url, headers, isCancelled);
        if (isCancelled()) {
            try { req.destroy(); } catch {}
            try { res.destroy(); } catch {}
            return { ok: false, superseded: true };
        }

        const contentLength = Number(res.headers['content-length']) || 0;
        const streamId = api.luma_stream_create(contentLength);
        const cachePath = cachePathForUrl(url);
        const partial = `${cachePath}.${process.pid}.${gen}.part`;

        let fileStream = null;
        let fileWriteFailed = false;
        try {
            fs.mkdirSync(STREAM_DIR, { recursive: true });
            fileStream = fs.createWriteStream(partial);
            fileStream.on('error', () => { fileWriteFailed = true; });
        } catch {
            fileStream = null;
            fileWriteFailed = true;
        }
        const cleanupPartial = () => {
            if (fileStream) {
                try { fileStream.destroy(); } catch {}
                fileStream = null;
            }
            try { if (fs.existsSync(partial)) fs.unlinkSync(partial); } catch {}
        };

        let rangeTimer = null;
        let rangeReq = null;
        let rangeInFlight = false;
        let finished = false;
        let aborted = false;
        // 背压：CDN 比播放快几百倍，不限速的话整首（几百 MB）会先进内存。按 C++ 侧
        // 「已下载未消费」的字节数暂停/恢复响应；磁盘写不动时也一并暂停。
        const BACKLOG_HIGH_BYTES = 48 * 1024 * 1024;
        const BACKLOG_LOW_BYTES = 8 * 1024 * 1024;
        let streamPaused = false;
        let fileDrainPending = false;
        const applyBackpressure = () => {
            if (aborted || finished) return;
            if (typeof api.luma_stream_backlog !== 'function') return;
            let backlog = 0;
            try { backlog = Number(api.luma_stream_backlog(streamId)) || 0; } catch { return; }
            // fileWriteFailed 之后 drain 永远不会来，别拿它当暂停条件，否则网络永久停住。
            const writeBlocked = fileDrainPending && !fileWriteFailed;
            if (!streamPaused && (backlog >= BACKLOG_HIGH_BYTES || writeBlocked)) {
                streamPaused = true;
                try { res.pause(); } catch {}
            } else if (streamPaused && backlog <= BACKLOG_LOW_BYTES && !writeBlocked) {
                streamPaused = false;
                try { res.resume(); } catch {}
            }
        };
        // 磁盘写满/写慢时 write() 返回 false：等 drain 再放行网络，别在 Node 里堆一份。
        if (fileStream) fileStream.on('drain', () => { fileDrainPending = false; });

        const session = {
            streamId,
            abort: () => {
                if (aborted) return;
                aborted = true;
                if (rangeTimer) { clearInterval(rangeTimer); rangeTimer = null; }
                if (rangeReq) { try { rangeReq.destroy(); } catch {} rangeReq = null; }
                try { req.destroy(); } catch {}
                try { res.destroy(); } catch {}
                try { api.luma_stream_abort(streamId); } catch {}
                if (!finished) cleanupPartial();
            },
        };
        activeStreamSession = session;

        // 轮询 C++ 的按需 Range 请求（处理尾部的 ID3v1/moov 探测、下载中拖进度条、
        // 以及播完之后拖回已被裁剪掉的开头），顺带做背压。
        const pollRangeAndBackpressure = () => {
            applyBackpressure();
            if (aborted || rangeInFlight) return;
            let spec = '';
            try { spec = api.luma_stream_take_range_request(streamId) || ''; } catch { return; }
            if (!spec) return;
            const space = spec.indexOf(' ');
            if (space <= 0) return;
            const offset = Number(spec.slice(0, space));
            const length = Number(spec.slice(space + 1));
            if (!Number.isFinite(offset) || !Number.isFinite(length) || length <= 0) return;

            rangeInFlight = true;
            const client = finalUrl.startsWith('https:') ? https : http;
            const endByte = offset + length - 1;
            const rReq = client.get(finalUrl, {
                headers: {
                    'User-Agent': 'Mozilla/5.0',
                    ...(headers || {}),
                    Range: `bytes=${offset}-${endByte}`,
                },
            }, (rRes) => {
                if (aborted || rRes.statusCode !== 206) {
                    rRes.resume();
                    rangeInFlight = false;
                    rangeReq = null;
                    if (!aborted) {
                        try { api.luma_stream_mark_range_unsupported(streamId); } catch {}
                    }
                    return;
                }
                let cursor = parseContentRangeStart(rRes.headers['content-range'], offset);
                rRes.on('data', (chunk) => {
                    if (aborted) { rRes.destroy(); return; }
                    try { api.luma_stream_push_at(streamId, cursor, chunk, chunk.length); } catch {}
                    cursor += chunk.length;
                });
                const doneRange = () => {
                    rangeInFlight = false;
                    rangeReq = null;
                };
                rRes.on('end', doneRange);
                rRes.on('close', doneRange);
                rRes.on('error', () => {
                    doneRange();
                    if (!aborted) {
                        try { api.luma_stream_mark_range_unsupported(streamId); } catch {}
                    }
                });
            });
            rangeReq = rReq;
            // 片段请求卡住时不能一直占着 rangeInFlight：超时就当服务器不支持随机读，退回顺序下载。
            rReq.setTimeout(RANGE_TIMEOUT_MS, () => {
                rReq.destroy(new Error('获取音频片段超时'));
            });
            rReq.on('error', () => {
                rangeInFlight = false;
                rangeReq = null;
                if (!aborted) {
                    try { api.luma_stream_mark_range_unsupported(streamId); } catch {}
                }
            });
        };
        const startPolling = (intervalMs) => {
            if (rangeTimer) clearInterval(rangeTimer);
            rangeTimer = setInterval(pollRangeAndBackpressure, intervalMs);
        };
        startPolling(15);

        res.on('data', (chunk) => {
            if (aborted) { res.destroy(); return; }
            // koffi 调用抛错（会话已被 abort、DLL 卸载）不该把整个主进程带崩：这是事件回调，
            // 未捕获异常会直接终止 Electron 主进程。
            try { api.luma_stream_push(streamId, chunk, chunk.length); } catch {}
            if (fileStream && !fileWriteFailed && !fileDrainPending) {
                try { fileDrainPending = !fileStream.write(chunk); } catch { fileWriteFailed = true; }
            }
            applyBackpressure();
        });

        res.on('end', () => {
            if (aborted) { if (rangeTimer) { clearInterval(rangeTimer); rangeTimer = null; } cleanupPartial(); return; }
            if (!res.complete) {
                if (rangeTimer) { clearInterval(rangeTimer); rangeTimer = null; }
                api.luma_stream_fail(streamId, '流媒体连接意外中断');
                cleanupPartial();
                return;
            }
            finished = true;
            api.luma_stream_finish(streamId);
            // 会话不注销、轮询也不关：播完之后拖回已被裁剪掉的开头仍要按需取 Range。
            // 只是把节奏放慢（4Hz 足够，回拖时多等一两百毫秒无感），真正释放交给 abort。
            startPolling(250);
            if (fileStream && !fileWriteFailed) {
                const closing = fileStream;
                fileStream = null;
                closing.end(() => {
                    try {
                        if (!fileWriteFailed) {
                            fs.renameSync(partial, cachePath);
                            pruneStreamCache();
                        } else {
                            cleanupPartial();
                        }
                    } catch {
                        cleanupPartial();
                    }
                });
            } else {
                cleanupPartial();
            }
        });

        res.on('close', () => {
            if (finished || aborted) return;
            if (rangeTimer) { clearInterval(rangeTimer); rangeTimer = null; }
            api.luma_stream_fail(streamId, '流媒体连接意外中断');
            cleanupPartial();
        });

        const failStream = (error) => {
            if (rangeTimer) { clearInterval(rangeTimer); rangeTimer = null; }
            if (!finished && !aborted) {
                aborted = true;
                api.luma_stream_fail(streamId, error?.message || '流媒体下载失败');
                cleanupPartial();
            }
        };
        res.on('error', failStream);
        req.on('error', failStream);

        const errBuf = Buffer.alloc(1024);
        let ok = false;
        try {
            ok = await new Promise((resolve, reject) => {
                api.luma_open_stream.async(
                    streamId, opts.backend, opts.device, opts.mode,
                    opts.pcmRate, opts.forceRate, opts.downmix, opts.map,
                    opts.volume, opts.position, opts.limit, opts.gainLinear, opts.cueStart, opts.fadeIn,
                    errBuf, errBuf.length,
                    (error, result) => (error ? reject(error) : resolve(result))
                );
            });
        } catch (error) {
            // koffi 层报错时不会有人替我们收尾：不 abort 的话，这条下载和 C++ 侧那块缓冲
            // 会一直挂着，还占着 activeStreamSession 名额。
            session.abort();
            if (activeStreamSession === session) activeStreamSession = null;
            return { ok: false, error: error?.message || '流媒体打开失败' };
        }

        if (isCancelled()) {
            session.abort();
            return { ok: false, superseded: true };
        }

        if (!ok) {
            const msg = decodeCStr(errBuf) || api.luma_error() || 'Failed to open stream';
            session.abort();
            if (activeStreamSession === session) activeStreamSession = null;
            console.warn('[LumaAudio] stream open failed:', msg);
            return { ok: false, error: msg };
        }

        const state = JSON.parse(api.luma_state() || '{}');
        console.log('[LumaAudio] opened (streaming):', {
            backend: state.backend,
            rate: state.rate,
            channels: state.channels,
            deviceBits: state.deviceBits,
            latencyMs: state.latencyMs,
        });
        return { ok: true };
    },

    // 以下都是「会阻塞几毫秒到几秒」的原生调用。koffi 的同步调用跑在 Electron 主线程上，
    // 而 open() 现在是异步的、会在 DLL 里持一段时间的生命周期锁——同步调用一旦撞上它，
    // 整个主进程（窗口、IPC、菜单）就停住了。统一走 .async()，让主线程永远不被原生调用占住。
    async pause(pauseVal) {
        try {
            const api = ensureLoaded();
            const ok = await new Promise((resolve, reject) => {
                api.luma_pause.async(pauseVal ? 1 : 0, (error, result) => (error ? reject(error) : resolve(result)));
            });
            return { ok: Boolean(ok) };
        } catch (error) {
            return { ok: false, error: error.message };
        }
    },

    fade(target, seconds) {
        try {
            const api = ensureLoaded();
            return { ok: Boolean(api.luma_fade(Number(target) || 0, Number(seconds) || 0)) };
        } catch (error) {
            return { ok: false, error: error.message };
        }
    },

    async fadeWait(target, seconds) {
        try {
            const api = ensureLoaded();
            const ok = await new Promise((resolve, reject) => {
                api.luma_fade_wait.async(Number(target) || 0, Number(seconds) || 0, (error, result) => (error ? reject(error) : resolve(result)));
            });
            return { ok: Boolean(ok) };
        } catch (error) {
            return { ok: false, error: error.message };
        }
    },

    async seek(position) {
        // 拖进度条会连发几十个 seek，每个都要 join 解码线程 + 重新预缓冲（最长 15s）。
        // 只认最新一次，旧的算术上已经过期，没必要排队把设备占满。
        const seekGen = ++seekGeneration;
        try {
            const api = ensureLoaded();
            const ok = await new Promise((resolve, reject) => {
                api.luma_seek.async(Number(position) || 0, (error, result) => (error ? reject(error) : resolve(result)));
            });
            if (seekGen !== seekGeneration) return { ok: false, superseded: true };
            return { ok: Boolean(ok) };
        } catch (error) {
            return { ok: false, error: error.message };
        }
    },

    async stop() {
        openGeneration++;
        abortActiveStreamSession();
        try {
            const api = ensureLoaded();
            await new Promise((resolve, reject) => {
                api.luma_stop.async((error, result) => (error ? reject(error) : resolve(result)));
            });
            return { ok: true };
        } catch (error) {
            return { ok: false, error: error.message };
        }
    },

    async setVolume(volume) {
        try {
            const api = ensureLoaded();
            await new Promise((resolve, reject) => {
                api.luma_volume.async(Math.max(0, Math.min(1, Number(volume) || 0)), (error, result) => (error ? reject(error) : resolve(result)));
            });
            return { ok: true };
        } catch (error) {
            return { ok: false, error: error.message };
        }
    },

    getState() {
        try {
            const api = ensureLoaded();
            const raw = api.luma_state();
            // 空对象 = 当前没有引擎（open 期间 / 已 stop）。必须报 null，否则渲染进程会拿一个
            // 全 undefined 的状态覆盖 isLumaPlaying 和设置页读数。
            const state = raw && raw !== '{}' ? JSON.parse(raw) : null;
            return { ok: true, state };
        } catch (error) {
            return { ok: false, error: error.message, state: null };
        }
    },

    /**
     * The visualiser's spectrum, taken from the engine's decoded audio.
     *
     * Returns `{ rate, bins }` where bins is the engine's 1024 byte values, already decoded from the
     * wire form the DLL uses ("<rate> <base64>") so the renderer never sees an array of numbers.
     * An empty `bins` means no frame is available (nothing playing yet, the engine is closed, or the
     * DLL predates luma_spectrum) and callers keep the last one.
     */
    getSpectrum() {
        try {
            const api = ensureLoaded();
            if (!api.luma_spectrum) return { ok: true, rate: 0, bins: EMPTY_BINS };
            const raw = api.luma_spectrum();
            if (!raw) return { ok: true, rate: 0, bins: EMPTY_BINS };
            // Base64 never contains a space, so the first one separates the two fields.
            const split = raw.indexOf(' ');
            if (split <= 0) return { ok: true, rate: 0, bins: EMPTY_BINS };
            return {
                ok: true,
                rate: Number(raw.slice(0, split)) || 0,
                bins: new Uint8Array(Buffer.from(raw.slice(split + 1), 'base64')),
            };
        } catch (error) {
            return { ok: false, error: error.message, rate: 0, bins: EMPTY_BINS };
        }
    },

    shutdown() {
        openGeneration++;
        abortActiveStreamSession();
        if (bound && initialized) {
            try {
                bound.luma_shutdown();
            } catch {}
            initialized = false;
        }
    },

    /** Keeps a staged file out of the LRU sweep while it is still being played. */
    touchStagedFile,
};

module.exports = lumaAudioHost;
