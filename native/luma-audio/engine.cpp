#include "common.h"
#include "audio_math.h"
// 频谱参数由 src/services/analyserContract.ts 生成，两侧必须用同一份。
#include "spectrum_contract.h"
#include "bass.h"
#include "basswasapi.h"
#include "bassasio.h"
#include "bassmix.h"
#include <filesystem>
#include <vector>
#include <array>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <unordered_map>
#include <chrono>
#include <algorithm>
#include <objbase.h>
#include <cmath>
#include <cstring>
#include <memory>
#include <stdexcept>

#define API extern "C" __declspec(dllexport)
namespace fs=std::filesystem;
static fs::path appDir;
static std::mutex lifecycleGate;
static std::mutex enginePtrMutex;
static std::mutex errorMutex;
static std::mutex streamMapMutex;
// 「当前最新的一次 open」的序号。stop()/shutdown() 也递增它，好让卡在预缓冲里的旧 open 主动退出；
// 它不参与任何锁顺序，只用来判断「这次 open 是不是已经作废」。
static std::atomic<uint64_t> engineTicket{0};
static std::string errorText;
// 插件缺失不阻止初始化（常见格式仍能放），但不能静默：解码失败时把它带出来。
static std::string pluginWarning;
static bool initialized=false;
static thread_local std::string resultText;
static std::vector<HPLUGIN> plugins;

static void setLastError(const std::string& msg){
    std::lock_guard lock(errorMutex);
    errorText=msg;
}
static void writeErrBuf(char* buf,int cap,const char* msg){
    if(!buf||cap<=0)return;
    if(!msg){buf[0]='\0';return;}
    size_t len=std::strlen(msg);
    size_t copy=std::min(len,(size_t)(cap-1));
    if(copy>0)std::memcpy(buf,msg,copy);
    buf[copy]='\0';
}

// WASAPI（BASS_WASAPI_Init / GetDeviceInfo）走 COM：线程没有初始化过 COM 时它会失败，
// 而且只报一个 BASS_ERROR_UNKNOWN。koffi 的 .async() 把原生调用丢到线程池里执行，
// 那些线程默认没有 COM——所以每个可能碰设备/枚举的入口都先确保本线程初始化过。
static void ensureCom(){
    static thread_local bool done=false;
    if(done)return;
    done=true;
    HRESULT hr=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    // RPC_E_CHANGED_MODE：本线程已经以别的单元模型初始化过，直接用；不要 Uninitialize 别人的引用。
    (void)hr;
}

// 边下边播的渐进流缓冲：Node 主进程异步下载网络流并把分片推入这里，
// BASS 通过 STREAMFILE_NOBUFFER + BASS_FILEPROCS 按需随机读取；
// 若遇到末尾标签（ID3v1/APEv2/moov）或边下边拖进度条，按需请求一个 HTTP Range。
struct ProgressiveStream{
    struct RangeChunk{
        uint64_t offset=0;
        std::vector<uint8_t> bytes;
    };
    static constexpr size_t MAX_EXTRA_RANGE_BYTES=32*1024*1024;
    // 已经播过的部分不必一直留着：CDN 喂得比播放快，整首常驻内存会让长无损曲目把主进程吃爆。
    // 只保留 consumed 之前 8MB（几十秒）供小范围回拖，更远的位置靠 HTTP Range 重新取。
    static constexpr size_t TRIM_THRESHOLD_BYTES=64*1024*1024;
    static constexpr uint64_t KEEP_BACK_BYTES=8*1024*1024;
    std::mutex mu;
    std::condition_variable cv;
    std::vector<uint8_t> data;
    // data[0] 在整条流里的绝对偏移。裁剪之后所有绝对位置都要减掉它。
    uint64_t dataBase=0;
    std::vector<RangeChunk> extraRanges;
    size_t extraRangeBytes=0;
    uint64_t expectedLength=0;
    bool finished=false;
    bool aborted=false;
    // 解码器已消费到的字节位置。Node 侧据此做背压（不再无上限往内存里灌整首）。
    std::atomic<uint64_t> consumed{0};
    bool rangeUnsupported=false;
    bool hasPendingRange=false;
    uint64_t pendingRangeOffset=0;
    uint64_t pendingRangeLength=0;
    uint64_t activeRangeStart=0;
    uint64_t activeRangeEnd=0;
    std::string error;

    explicit ProgressiveStream(uint64_t expectedLen):expectedLength(expectedLen){
        if(expectedLen>0){
            data.reserve((size_t)std::min<uint64_t>(expectedLen,64*1024*1024));
        }
    }
    void push(const uint8_t* bytes,size_t len){
        if(!bytes||!len)return;
        {
            std::lock_guard lock(mu);
            if(aborted||finished)return;
            data.insert(data.end(),bytes,bytes+len);
            trimLocked();
        }
        cv.notify_all();
    }
    void pushAt(uint64_t off,const uint8_t* bytes,size_t len){
        if(!bytes||!len)return;
        {
            std::lock_guard lock(mu);
            if(aborted)return;
            RangeChunk chunk;
            chunk.offset=off;
            chunk.bytes.assign(bytes,bytes+len);
            extraRangeBytes+=len;
            extraRanges.push_back(std::move(chunk));
            while(extraRangeBytes>MAX_EXTRA_RANGE_BYTES&&extraRanges.size()>1){
                extraRangeBytes-=extraRanges.front().bytes.size();
                extraRanges.erase(extraRanges.begin());
            }
        }
        cv.notify_all();
    }
    void finish(){
        {
            std::lock_guard lock(mu);
            if(expectedLength==0)expectedLength=dataBase+data.size();
            finished=true;
        }
        cv.notify_all();
    }
    /** 顺序下载到的绝对末尾位置。 */
    uint64_t seqEndLocked()const{return dataBase+data.size();}
    /** 丢掉已经播过、又离读游标足够远的前缀；只在持锁时调用。 */
    void trimLocked(){
        // 服务器不支持 Range、或长度未知（chunked，无法按偏移补取）时绝不能裁剪：
        // 丢掉的字节再也拿不回来，回拖就会变成「播到头」。
        if(rangeUnsupported||expectedLength==0)return;
        if(data.size()<TRIM_THRESHOLD_BYTES)return;
        const uint64_t played=consumed.load(std::memory_order_relaxed);
        const uint64_t keepFrom=played>KEEP_BACK_BYTES?played-KEEP_BACK_BYTES:0;
        if(keepFrom<=dataBase)return;
        uint64_t drop=keepFrom-dataBase;
        if(drop>data.size())drop=data.size();
        data.erase(data.begin(),data.begin()+(size_t)drop);
        dataBase+=drop;
    }
    void fail(const std::string& msg){
        {
            std::lock_guard lock(mu);
            if(!msg.empty())error=msg;
            aborted=true;
        }
        cv.notify_all();
    }
    void abort(){
        {
            std::lock_guard lock(mu);
            aborted=true;
        }
        cv.notify_all();
    }
    size_t copyAvailableLocked(uint64_t off,uint8_t* out,size_t maxLen)const{
        size_t copied=0;
        while(copied<maxLen){
            uint64_t pos=off+copied;
            if(pos>=dataBase&&pos<dataBase+data.size()){
                size_t rel=(size_t)(pos-dataBase);
                size_t chunk=std::min<size_t>(maxLen-copied,data.size()-rel);
                if(out)std::memcpy(out+copied,data.data()+rel,chunk);
                copied+=chunk;
                continue;
            }
            bool matched=false;
            for(const auto& rc:extraRanges){
                if(pos>=rc.offset&&pos<rc.offset+rc.bytes.size()){
                    size_t rel=(size_t)(pos-rc.offset);
                    size_t chunk=std::min<size_t>(maxLen-copied,rc.bytes.size()-rel);
                    if(out)std::memcpy(out+copied,rc.bytes.data()+rel,chunk);
                    copied+=chunk;
                    matched=true;
                    break;
                }
            }
            if(!matched)break;
        }
        return copied;
    }
};

struct StreamReader{
    std::shared_ptr<ProgressiveStream> stream;
    // 引擎侧的取消信号（指向 Engine::quit）。seek/stop 时让阻塞中的读/定位立刻返回 0/FALSE，
    // 否则 BASS 解码线程会一直卡在 cv 上，producer.join() 永远等不到，整个生命周期锁跟着死。
    std::atomic<bool>* cancel=nullptr;
    uint64_t cursor=0;
};

static std::unordered_map<uint32_t,std::shared_ptr<ProgressiveStream>> streamMap;
static uint32_t nextStreamId=1;

static void CALLBACK streamCloseProc(void*){
    // StreamReader 由 Engine 托管并在 BASS_StreamFree 之后释放，避免提前或重复释放。
}
static QWORD CALLBACK streamLenProc(void* user){
    auto* r=static_cast<StreamReader*>(user);
    if(!r||!r->stream)return 0;
    std::lock_guard lock(r->stream->mu);
    if(r->stream->expectedLength>0)return r->stream->expectedLength;
    if(r->stream->finished)return r->stream->seqEndLocked();
    return 0;
}
static BOOL CALLBACK streamSeekProc(QWORD offset,void* user){
    auto* r=static_cast<StreamReader*>(user);
    if(!r||!r->stream)return FALSE;
    auto cancelled=[&]{return r->cancel&&r->cancel->load(std::memory_order_acquire);};
    if(offset==0){r->cursor=0;return TRUE;}
    auto& s=*r->stream;
    std::unique_lock lock(s.mu);
    // 取消（seek/stop）必须打断等待：否则 producer.join() 等不到 BASS 解码线程返回。
    if(s.aborted||cancelled())return FALSE;
    if(s.expectedLength>0){
        if(offset>s.expectedLength)return FALSE;
        r->cursor=offset;
        s.consumed.store(offset,std::memory_order_relaxed);
        return TRUE;
    }
    // 没有 Content-Length（chunked）时只能等顺序下载追上：给个 5s 上限，
    // 否则网络停摆时这里会一直等下去，把生命周期锁和 seek 一起吊死。
    auto deadline=GetTickCount64()+5000;
    while(!(s.aborted||cancelled()||s.finished||s.seqEndLocked()>=offset)){
        if(GetTickCount64()>deadline)return FALSE;
        s.cv.wait_for(lock,std::chrono::milliseconds(20));
    }
    if(s.aborted||cancelled()||offset>s.seqEndLocked())return FALSE;
    r->cursor=offset;
    s.consumed.store(offset,std::memory_order_relaxed);
    return TRUE;
}
static DWORD CALLBACK streamReadProc(void* buffer,DWORD length,void* user){
    auto* r=static_cast<StreamReader*>(user);
    if(!r||!r->stream||!buffer||length==0)return 0;
    auto& s=*r->stream;
    auto cancelled=[&]{return r->cancel&&r->cancel->load(std::memory_order_acquire);};
    std::unique_lock lock(s.mu);
    if(s.expectedLength>0&&r->cursor>=s.expectedLength)return 0;
    uint64_t targetNeed=length;
    if(s.expectedLength>0){
        targetNeed=std::min<uint64_t>(length,s.expectedLength-r->cursor);
    }
    // 停滞看护：20 秒没有可读进展就按失败收尾。否则网络断了播放会悄悄冻在原地，
    // 界面照旧显示「正在播放」，用户既听不到声音也看不到任何错误。
    uint64_t lastReady=0;
    uint64_t lastProgressAt=GetTickCount64();
    for(;;){
        if(s.aborted||cancelled())return 0;
        size_t ready=s.copyAvailableLocked(r->cursor,nullptr,(size_t)targetNeed);
        // finished 只表示「顺序下载结束」。若这一段已经在裁剪窗口之前，还要等按需 Range 补回来，
        // 所以只有真的读到东西（或根本无法按需补取）才返回，否则交给下面的等待/看护。
        if(ready>=targetNeed||(s.finished&&(ready>0||s.rangeUnsupported))){
            size_t copied=s.copyAvailableLocked(r->cursor,static_cast<uint8_t*>(buffer),(size_t)targetNeed);
            r->cursor+=copied;
            s.consumed.store(r->cursor,std::memory_order_relaxed);
            return (DWORD)copied;
        }
        const uint64_t nowMs=GetTickCount64();
        if(ready!=lastReady){lastReady=ready;lastProgressAt=nowMs;}
        else if(nowMs-lastProgressAt>20000){
            if(s.error.empty())s.error="流媒体连接中断或过慢";
            s.aborted=true;
            s.cv.notify_all();
            return 0;
        }
        uint64_t missingAt=r->cursor+ready;
        const uint64_t seqEnd=s.seqEndLocked();
        // 读游标落在已被裁剪掉的窗口里，或者顺序下载还没追上：都去要一段 Range。
        const bool dropped=r->cursor<s.dataBase;
        const bool behind=missingAt>seqEnd+131072;
        if(s.expectedLength>0&&!s.rangeUnsupported&&(dropped||behind)){
            if(missingAt<s.activeRangeStart||missingAt>=s.activeRangeEnd){
                uint64_t reqStart=missingAt;
                uint64_t reqLen=0;
                if(!dropped&&s.expectedLength-missingAt<=524288){
                    // 末尾标签/moov 探测：一次拉取最后 512 KB（不重复已顺序下到的部分）。
                    reqStart=s.expectedLength>524288?std::max<uint64_t>(seqEnd,s.expectedLength-524288):seqEnd;
                    reqLen=s.expectedLength-reqStart;
                }else{
                    reqLen=std::max<uint64_t>(targetNeed-ready,524288);
                    if(reqStart+reqLen>s.expectedLength)reqLen=s.expectedLength-reqStart;
                }
                if(reqLen>0){
                    s.pendingRangeOffset=reqStart;
                    s.pendingRangeLength=reqLen;
                    s.hasPendingRange=true;
                    s.activeRangeStart=reqStart;
                    s.activeRangeEnd=reqStart+reqLen;
                }
            }
        }
        // 有超时的等待：网络停摆时也要周期性回头看一眼取消信号，不能无限挂住。
        s.cv.wait_for(lock,std::chrono::milliseconds(20));
    }
}

// 频谱参数（SPECTRUM_FFT / SPECTRUM_BINS / SPECTRUM_SMOOTHING / SPECTRUM_MIN_DB / SPECTRUM_MAX_DB）
// 来自 spectrum_contract.h，由 src/services/analyserContract.ts 生成。
// 两次计算的最小间隔。真正的节拍由窗口长度决定：2048 帧在 44.1k 下约 46ms（~22Hz），
// 48k 下约 42ms；这里只是下限，防止极低采样率时算得过密。
static constexpr uint64_t SPECTRUM_INTERVAL_MS=30;
// DSD 的可视化取样率。DSD 位流没法直接做 FFT：DoP 里每个 24-bit 样本装的是两个 DSD 字节，
// 原生模式干脆没有浮点样本。所以先做一阶 Sigma-Delta 解调（窗口内 1 的比例就是该时刻的电平），
// 抽到约 44.1k 再走同一套 FFT。定 44.1k 是为了和 PCM 的 bin 宽一致（44.1k/2048 约 21.5Hz）。
static constexpr double SPECTRUM_DSD_RATE=44100.0;
// 解调窗口的上下限，单位是 DSD 位。64 位约 1.45us：更短噪声太大，更长则低频被抹平。
static constexpr unsigned SPECTRUM_DSD_MIN_BITS=64;
static constexpr unsigned SPECTRUM_DSD_MAX_BITS=4096;

// 一个字节里 1 的个数。DSD 解调每个字节算一次；位运算版本只有几条指令，
// 不查表也不引平台 intrinsics，MSVC 与 MinGW 都能编。
static inline unsigned popcount8(uint8_t v){
    v=(uint8_t)(v-((v>>1)&0x55u));
    v=(uint8_t)((v&0x33u)+((v>>2)&0x33u));
    return (unsigned)((v+(v>>4))&0x0Fu);
}

// 一帧频谱走 base64：1024 个数用 JSON 传约 4KB，主进程还要解析成数字数组、过一遍结构化克隆；
// base64 只有 1.4KB，接收端一次解码就是字节。Base64 不含空格，所以代价只有一次字符串拼接。
static std::string base64Bytes(const uint8_t* data,size_t length){
    static const char alphabet[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((length+2)/3*4);
    size_t i=0;
    for(;i+3<=length;i+=3){
        uint32_t v=((uint32_t)data[i]<<16)|((uint32_t)data[i+1]<<8)|(uint32_t)data[i+2];
        out.push_back(alphabet[(v>>18)&63]);out.push_back(alphabet[(v>>12)&63]);
        out.push_back(alphabet[(v>>6)&63]);out.push_back(alphabet[v&63]);
    }
    if(i<length){
        uint32_t v=(uint32_t)data[i]<<16;
        if(i+1<length)v|=(uint32_t)data[i+1]<<8;
        out.push_back(alphabet[(v>>18)&63]);out.push_back(alphabet[(v>>12)&63]);
        out.push_back(i+1<length?alphabet[(v>>6)&63]:'=');out.push_back('=');
    }
    return out;
}

// 迭代式 radix-2 复数 FFT。只在这里用，规模固定 2048，不引第三方库。
static void spectrumFft(std::vector<float>& re,std::vector<float>& im){    const unsigned n=(unsigned)re.size();
    for(unsigned i=1,j=0;i<n;++i){
        unsigned bit=n>>1;
        for(;j&bit;bit>>=1)j^=bit;
        j^=bit;
        if(i<j){std::swap(re[i],re[j]);std::swap(im[i],im[j]);}
    }
    for(unsigned len=2;len<=n;len<<=1){
        double angle=-2.0*3.14159265358979323846/(double)len;
        double wr=std::cos(angle),wi=std::sin(angle);
        for(unsigned i=0;i<n;i+=len){
            double cr=1.0,ci=0.0;
            for(unsigned k=0;k<len/2;++k){
                unsigned a=i+k,b=a+len/2;
                float tr=(float)(re[b]*cr-im[b]*ci);
                float ti=(float)(re[b]*ci+im[b]*cr);
                re[b]=re[a]-tr;im[b]=im[a]-ti;
                re[a]+=tr;im[a]+=ti;
                double nextCr=cr*wr-ci*wi;ci=cr*wi+ci*wr;cr=nextCr;
            }
        }
    }
}

// BASS_WASAPI_INFO.format -> 设备实际位深；float 也按 32-bit 计。
static int wasapiFormatBits(DWORD format){
    switch(format){
        case BASS_WASAPI_FORMAT_8BIT:return 8;
        case BASS_WASAPI_FORMAT_16BIT:return 16;
        case BASS_WASAPI_FORMAT_24BIT:return 24;
        case BASS_WASAPI_FORMAT_32BIT:
        case BASS_WASAPI_FORMAT_FLOAT:return 32;
        default:return 0;
    }
}

// BASS_ASIO 通道格式 -> 位深；DSD 与未知格式返回 0。
static int asioFormatBits(DWORD format){
    if(format&BASS_ASIO_FORMAT_DITHER)format&=~BASS_ASIO_FORMAT_DITHER;
    switch(format){
        case BASS_ASIO_FORMAT_16BIT:return 16;
        case BASS_ASIO_FORMAT_24BIT:return 24;
        case BASS_ASIO_FORMAT_32BIT:
        case BASS_ASIO_FORMAT_32BIT16:
        case BASS_ASIO_FORMAT_32BIT18:
        case BASS_ASIO_FORMAT_32BIT20:
        case BASS_ASIO_FORMAT_32BIT24:
        case BASS_ASIO_FORMAT_FLOAT:return 32;
        default:return 0;
    }
}

class Worker {
    HANDLE process=nullptr, pipe=nullptr;
public:
    DsdHeader header{};
    ~Worker(){stop();}
    void cancel(){if(process)TerminateProcess(process,0);}
    void stop(){if(process){TerminateProcess(process,0);WaitForSingleObject(process,2000);CloseHandle(process);process=nullptr;}if(pipe){CloseHandle(pipe);pipe=nullptr;}}
    void read(void* out,size_t size) {
        auto data=(uint8_t*)out;
        while(size){DWORD got=0;if(!ReadFile(pipe,data,(DWORD)std::min<size_t>(size,1<<20),&got,nullptr)||!got)throw std::runtime_error("DSD 解码进程中断或文件损坏");data+=got;size-=got;}
    }
    void start(const std::wstring& file,int track,bool pcm,int rate,double position) {
        SECURITY_ATTRIBUTES sa{sizeof(sa),nullptr,TRUE};HANDLE writer=nullptr;
        if(!CreatePipe(&pipe,&writer,&sa,0))throw std::runtime_error("无法建立 DSD 数据管道");
        SetHandleInformation(pipe,HANDLE_FLAG_INHERIT,0);
        auto exe=(appDir/L"LumaDsd.exe").wstring();
        std::wstring cmd=L"\""+exe+L"\" --stream \""+file+L"\" "+std::to_wstring(track)+(pcm?L" pcm ":L" raw ")+std::to_wstring(rate)+L" "+std::to_wstring(position);
        STARTUPINFOW si{sizeof(si)};si.dwFlags=STARTF_USESTDHANDLES;si.hStdOutput=writer;si.hStdError=GetStdHandle(STD_ERROR_HANDLE);si.hStdInput=GetStdHandle(STD_INPUT_HANDLE);
        PROCESS_INFORMATION pi{};
        bool ok=CreateProcessW(exe.c_str(),cmd.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW,nullptr,appDir.c_str(),&si,&pi);
        CloseHandle(writer);
        if(!ok)throw std::runtime_error("无法启动 LumaDsd.exe");
        process=pi.hProcess;CloseHandle(pi.hThread);
        auto deadline=GetTickCount64()+15000;
        while(true){DWORD available=0;if(!PeekNamedPipe(pipe,nullptr,0,nullptr,&available,nullptr))throw std::runtime_error("DSD 文件无法解码");if(available>=sizeof(header))break;if(GetTickCount64()>deadline)throw std::runtime_error("DSD 解码启动超时");Sleep(5);}
        read(&header,sizeof(header));
        if(header.magic!=0x414d554c||header.version!=1||header.channels<1||header.channels>8||header.rate<1)throw std::runtime_error("DSD 解码协议无效");
    }
};

struct Engine {
    std::wstring file; int track=1,backend=1,device=-1,dsdMode=0,pcmRate=176400,forceRate=0;
    bool downmix=false,dsd=false,wasapi=false,asio=false;
    HSTREAM source=0,mixer=0;
    std::unique_ptr<Worker> worker;
    std::unique_ptr<StreamReader> streamReader;
    uint32_t sourceRate=0,channels=0,rate=0,sourceChannels=0,bits=0;
    double duration=0,latency=0;
    std::atomic<double> offset{0.0};
    // cue 拆轨的播放上限（绝对秒）。<=0 表示整轨播放。
    double limit=0;
    // cue 曲目的固定起点，与续播/定位后的解码位置 offset 分开保存。
    double origin=0;
    std::vector<uint8_t> ring=std::vector<uint8_t>(16*1024*1024);
    std::atomic<uint64_t> head{0},tail{0},played{0},underruns{0};
    std::atomic<bool> quit{false},ended{false},failed{false},playing{false},seeking{false};
    std::atomic<float> volume{0.8f};
    std::thread producer;
    // 解码线程写、状态轮询读：必须加锁，否则 std::string 的并发读写是未定义行为（会崩）。
    std::mutex failureMutex;
    std::string failure;
    // 本引擎的开启序号。stop()/更新的 open 会递增全局序号，让还在预缓冲里的旧 open 尽早放弃。
    uint64_t ticket=0;
    std::vector<uint8_t> pending;size_t pendingOffset=0;
    int mapping[8]{0,1,2,3,4,5,6,7};
    bool dopMarker=false;
    // ReplayGain 音量修正（线性倍率）。只乘在 PCM 浮点样本上，
    // 不重采样、不改 DSD 字节流，所以不破坏位完美回放路径。
    float gainLinear=1.f;
    // 可视化频谱：从解码出来的 PCM 上取样，不碰送往声卡的缓冲，也不在设备回调里算。
    // 独占模式下网页那一路已经不再送往扬声器，频谱只能从这里来。
    // 带环形缓冲字节偏移的频谱快照队列：luma_spectrum() 按当前真实已播放位置对齐，
    // 避免预缓冲超前导致频谱动画提前于声音。
    struct SpectrumFrame{
        uint64_t atPlayedBytes=0;
        uint32_t rate=0;
        std::array<uint8_t,SPECTRUM_BINS> bins{};
    };
    static constexpr size_t SPECTRUM_HISTORY_LEN=128;
    std::array<float,SPECTRUM_FFT> window{};
    unsigned windowFill=0;
    uint64_t spectrumSampleCounter=0;
    uint64_t producedBytes=0;
    // 这一帧频谱对应的样本率：PCM 是输出率，DSD 是解调后的率，前端按它算 bin 宽。
    uint32_t spectrumInputRate=0;
    // 由解码线程写、luma_spectrum 在主线程读，两边不共用 gate，所以这一份单独加锁。
    std::array<SpectrumFrame,SPECTRUM_HISTORY_LEN> spectrumHistory{};
    size_t spectrumWriteIdx=0;
    size_t spectrumHistoryCount=0;
    std::mutex spectrumMutex;
    float smoothed[SPECTRUM_BINS]{};
    std::atomic<bool> spectrumValid{false};
    // DSD 解调状态：一阶 Sigma-Delta，窗口按位计。位流按「每组 dsdGroupChannels 个字节」交错
    // （每声道每字节 8 个 DSD 位），各声道严格同步推进，所以一个计数器就够。
    // 分组用的是源声道数而不是输出声道数：解调读的是位流本来的交错方式。
    uint32_t dsdWindowBytes=0;
    uint32_t dsdGroupChannels=0;
    uint32_t dsdFilled=0;
    std::vector<uint32_t> dsdChannelOnes;

    /** 推进频谱滑窗；按音频样本时距而非墙钟节流，攒满一窗且到步距就重算一帧。 */
    void pushSpectrumSample(float sample,uint64_t bytePos){
        window[windowFill++]=sample;
        ++spectrumSampleCounter;
        if(windowFill<SPECTRUM_FFT)return;
        windowFill=0;
        uint32_t effectiveRate=spectrumInputRate?spectrumInputRate:(rate?rate:44100);
        uint64_t minSamples=std::max<uint64_t>(SPECTRUM_FFT,((uint64_t)effectiveRate*SPECTRUM_INTERVAL_MS)/1000);
        if(spectrumSampleCounter<minSamples)return;
        spectrumSampleCounter=0;
        computeSpectrum(bytePos);
    }
    // 只在 produce() 线程里调用：把刚解出的 float PCM 混成单声道填进滑动窗。
    void feedSpectrum(const float* samples,size_t frames,uint64_t baseBytePos){
        if(dsd&&dsdMode!=0)return;
        if(!channels||!frames)return;
        spectrumInputRate=rate;
        const size_t fSize=frameSize();
        for(size_t f=0;f<frames;++f){
            float sum=0.f;
            for(unsigned c=0;c<channels;++c)sum+=samples[f*channels+c];
            pushSpectrumSample(sum/(float)channels,baseBytePos+(uint64_t)(f+1)*fSize);
        }
    }
    /**
     * DSD 位流解调后再喂频谱。
     *
     * 1-bit 噪声整形码流没有能把 FFT 直接吃下去的浮点样本，所以取窗口内 1 的比例：
     * 比例 2x-1 就是该时刻的模拟电平，这是最省的一阶 Sigma-Delta 解调。窗口长按源位率
     * 除到约 44.1k 定：DSD64（2.8224M）取 64 位 = 8 字节，DSD128 取 128 位，依次类推。
     *
     * 取样点必须在这里、在 push() 与 pack_dop() 之前：只读不改，位完美透传路径不受影响。
     */
    void feedDsdSpectrum(const uint8_t* data,size_t length,uint64_t baseOutputBytePos){
        if(!(dsd&&dsdMode!=0)||!dsdWindowBytes||!dsdGroupChannels||!length)return;
        const size_t groups=length/dsdGroupChannels;
        if(!groups)return;
        spectrumInputRate=(uint32_t)std::llround((double)sourceRate/((double)dsdWindowBytes*8.0));
        const double total=(double)dsdWindowBytes*8.0;
        const uint64_t outBytesPerGroup=(dsdMode==2)?(uint64_t)dsdGroupChannels:(uint64_t)dsdGroupChannels*2;
        for(size_t g=0;g<groups;++g){
            const uint8_t* group=data+g*dsdGroupChannels;
            for(unsigned c=0;c<dsdGroupChannels;++c)dsdChannelOnes[c]+=popcount8(group[c]);
            if(++dsdFilled<dsdWindowBytes)continue;
            // 一个窗口满：每声道 1 的比例映射到 [-1,1]，再按声道平均成单声道。
            float sum=0.f;
            for(unsigned c=0;c<dsdGroupChannels;++c){
                sum+=(float)(2.0*(double)dsdChannelOnes[c]/total-1.0);
                dsdChannelOnes[c]=0;
            }
            dsdFilled=0;
            pushSpectrumSample(sum/(float)dsdGroupChannels,baseOutputBytePos+(uint64_t)(g+1)*outBytesPerGroup);
        }
    }
    /** 按源位率把解调窗口定到约 44.1k；非 DSD 透传时清空状态。 */
    void setupDsdSpectrum(){
        dsdWindowBytes=0;dsdGroupChannels=0;dsdFilled=0;dsdChannelOnes.clear();
        if(!(dsd&&dsdMode!=0)||!sourceRate||!channels||!sourceChannels)return;
        // 解调必须按源位流的交错单位切字节。两者目前总相等（DSD 透传既不允许共享模式，也不会
        // downmix），但不相等时宁可一帧都不出，也不要给出一帧错位却看起来「有反应」的频谱。
        if(sourceChannels!=channels)return;
        dsdGroupChannels=sourceChannels;
        dsdChannelOnes.assign(dsdGroupChannels,0);
        // 每窗口位数取 8 的整数倍，保证正好按字节消费。
        unsigned bits=(unsigned)std::llround((double)sourceRate/SPECTRUM_DSD_RATE/8.0)*8;
        if(bits<SPECTRUM_DSD_MIN_BITS)bits=SPECTRUM_DSD_MIN_BITS;
        if(bits>SPECTRUM_DSD_MAX_BITS)bits=SPECTRUM_DSD_MAX_BITS;
        dsdWindowBytes=bits/8;
    }
    void computeSpectrum(uint64_t bytePos){
        std::vector<float> re(window.begin(),window.end());
        std::vector<float> im(SPECTRUM_FFT,0.f);
        // Blackman 窗，和 AnalyserNode 内部用的窗一致，减少截断造成的频谱泄漏。
        for(unsigned i=0;i<SPECTRUM_FFT;++i){
            double phase=2.0*3.14159265358979323846*(double)i/(double)(SPECTRUM_FFT-1);
            double w=0.42-0.5*std::cos(phase)+0.08*std::cos(2.0*phase);
            re[i]=(float)(re[i]*w);
        }
        spectrumFft(re,im);
        SpectrumFrame entry{};
        entry.atPlayedBytes=bytePos;
        entry.rate=spectrumInputRate?spectrumInputRate:rate;
        for(unsigned bin=0;bin<SPECTRUM_BINS;++bin){
            // 幅度转 dBFS 再映射到 0..255，公式与 AnalyserNode 的 getByteFrequencyData 一致。
            double magnitude=std::sqrt((double)re[bin]*re[bin]+(double)im[bin]*im[bin])/(double)SPECTRUM_FFT;
            if(magnitude<1e-12)magnitude=1e-12;
            double db=20.0*std::log10(magnitude);
            double normalized=(db-SPECTRUM_MIN_DB)/(SPECTRUM_MAX_DB-SPECTRUM_MIN_DB);
            normalized=std::clamp(normalized,0.0,1.0);
            float value=(float)normalized*255.f;
            // 平滑按上一帧的值推进，避免频段跳变。
            smoothed[bin]=SPECTRUM_SMOOTHING*smoothed[bin]+(1.f-SPECTRUM_SMOOTHING)*value;
            float out=smoothed[bin];
            entry.bins[bin]=(uint8_t)(out<0.f?0:out>255.f?255:out);
        }
        {
            std::lock_guard frameLock(spectrumMutex);
            spectrumHistory[spectrumWriteIdx]=entry;
            spectrumWriteIdx=(spectrumWriteIdx+1)%SPECTRUM_HISTORY_LEN;
            if(spectrumHistoryCount<SPECTRUM_HISTORY_LEN)++spectrumHistoryCount;
        }
        spectrumValid.store(true,std::memory_order_release);
    }
    void resetSpectrum(){
        windowFill=0;
        spectrumSampleCounter=0;
        dsdFilled=0;
        for(uint32_t& ones:dsdChannelOnes)ones=0;
        for(float& v:smoothed)v=0.f;
        {
            std::lock_guard frameLock(spectrumMutex);
            spectrumWriteIdx=0;
            spectrumHistoryCount=0;
        }
        spectrumValid.store(false,std::memory_order_release);
    }
    // 输出设备被系统移除（拔 USB DAC / 驱动重置），与解码失败区分开以便自动恢复。
    std::atomic<bool> deviceGone{false};
    // 设备实际协商出的位深；0 表示未知或 DSD 透传（那里没有 PCM 位深可言）。
    int deviceBits=0;
    // 引擎侧淡入淡出：网页那一路在接管后被静音，淡入淡出只能在这里做。
    // 0..1 的当前增益，按每次回调的样本数逐点推进，避免开关处出现爆音。
    std::atomic<float> fade{1.f};
    std::atomic<float> fadeTarget{1.f};
    // 每帧需要的秒数由 rate 决定；pull() 里按实际样本推进。
    std::atomic<float> fadeSeconds{0.25f};
    // 每个样本走一步，避免一次回调一个台阶产生的咔哒声。
    void applyFade(float* samples,size_t frames){
        float target=fadeTarget.load();
        float current=fade.load();
        if(current==target&&target==1.f)return;
        float seconds=fadeSeconds.load();
        if(!(seconds>0.f)){fade.store(target);if(target!=1.f)for(size_t i=0;i<frames*channels;++i)samples[i]*=target;return;}
        float perFrame=1.f/(seconds*(float)rate);
        for(size_t frame=0;frame<frames;++frame){
            if(current<target)current=std::min(target,current+perFrame);else if(current>target)current=std::max(target,current-perFrame);
            float* sample=samples+frame*channels;
            for(unsigned c=0;c<channels;++c)sample[c]*=current;
        }
        fade.store(current);
    }
    ~Engine(){stop();}
    // 只有已初始化的后端才需要重新选设备；另外 WASAPI 的设备是按索引的，
    // 这里补上失败的一次性重试（驱动切换瞬间常见）。
    void activate(){
        if(wasapi){for(int i=0;i<2;++i){if(BASS_WASAPI_SetDevice(device))break;Sleep(10);}}
        if(asio){for(int i=0;i<2;++i){if(BASS_ASIO_SetDevice(device))break;Sleep(10);}}
    }
    void stop(){
        playing=false;quit=true;
        activate();
        if(wasapi)BASS_WASAPI_SetNotify(nullptr,nullptr);
        if(asio)BASS_ASIO_SetNotify(nullptr,nullptr);
        if(wasapi){BASS_WASAPI_Stop(TRUE);BASS_WASAPI_Free();wasapi=false;}
        if(asio){BASS_ASIO_Stop();BASS_ASIO_Free();asio=false;}
        // Kill a blocked pipe producer or progressive stream before joining producer.
        if(worker)worker->cancel();
        if(streamReader&&streamReader->stream)streamReader->stream->abort();
        if(producer.joinable())producer.join();
        if(mixer){BASS_StreamFree(mixer);mixer=0;}if(source){BASS_StreamFree(source);source=0;}
        streamReader.reset();
        worker.reset();
    }
    size_t frameSize()const{return channels*(dsd&&dsdMode==2?1:4);}
    void setFailure(std::string msg){std::lock_guard lock(failureMutex);failure=std::move(msg);}
    std::string failureSnapshot(){std::lock_guard lock(failureMutex);return failure;}
    // 这次 open/seek 是否已经被更新的 open 或 stop 取代（预缓冲阶段要不停回头看）。
    bool superseded()const{return ticket!=engineTicket.load(std::memory_order_acquire);}
    bool cancelled()const{return quit.load(std::memory_order_acquire)||superseded();}
    double streamBytesPerSecond()const{return (double)rate*frameSize()/(dsd&&dsdMode==2?8.0:1.0);}
    // 限制解码线程最多超前输出约 1 秒（保底 256 KB），既足够吸收磁盘/解码抖动，
    // 又能把频谱快照队列严格覆盖到当前播放窗口。
    size_t maxAheadBytes()const{
        double bps=streamBytesPerSecond();
        size_t target=bps>0.0?(size_t)std::llround(bps):256*1024;
        size_t clamped=std::clamp<size_t>(target,256*1024,ring.size());
        size_t fSize=frameSize();
        return fSize>0?(clamped-(clamped%fSize)):clamped;
    }
    size_t push(const uint8_t* data,size_t length){
        const size_t maxAhead=maxAheadBytes();
        size_t done=0;
        while(done<length&&!quit){auto h=head.load(std::memory_order_relaxed);auto t=tail.load(std::memory_order_acquire);size_t ahead=(size_t)(h-t);size_t room=ahead<maxAhead?(maxAhead-ahead):0;if(!room){Sleep(2);continue;}auto n=std::min({room,length-done,ring.size()-(size_t)(h%ring.size())});memcpy(ring.data()+h%ring.size(),data+done,n);head.store(h+n,std::memory_order_release);done+=n;}
        return done;
    }
    DWORD pull(void* buffer,DWORD length){
        auto t=tail.load(std::memory_order_relaxed);auto h=head.load(std::memory_order_acquire);
        size_t n=std::min<size_t>(length,h-t);n-=n%frameSize();
        // cue 曲目只放到 limit 为止：截断后按静音补齐，绝不越过下一首的起点。
        // 截断不是欠载（欠载会拉高 underruns 计数、污染 UI 回归的断言），所以单独标记。
        bool truncated=false;
        if(limit>0){
            double bytesPerSecond=(double)rate*frameSize()/(dsd&&dsdMode==2?8:1);
            uint64_t total=(uint64_t)std::llround(std::max(0.0,(playable()-offset.load(std::memory_order_acquire))*bytesPerSecond)/frameSize())*frameSize();
            auto consumed=played.load();
            uint64_t budget=consumed<total?total-consumed:0;
            if(budget<length)truncated=true;
            if(n>budget)n=(size_t)budget;
        }
        auto first=std::min(n,ring.size()-(size_t)(t%ring.size()));memcpy(buffer,ring.data()+t%ring.size(),first);if(n>first)memcpy((uint8_t*)buffer+first,ring.data(),n-first);
        tail.store(t+n,std::memory_order_release);played+=n;
        if(n<length){
            if(!ended&&!quit&&!truncated)underruns++;
            if(dsd&&dsdMode==2)memset((uint8_t*)buffer+n,0x69,length-n);
            else if(dsd&&dsdMode==1){
                // Derive marker continuation from last valid frame, including underrun boundaries.
                bool marker=false;if(n>=frameSize()){float sample=((float*)buffer)[n/4-channels];int v=(int)std::lrint(sample*8388608.f);marker=((v>>16)&255)==0x05;}
                dop_silence((float*)((uint8_t*)buffer+n),(length-n)/frameSize(),channels,marker);
            }else memset((uint8_t*)buffer+n,0,length-n);
        }
        // ReplayGain 折进软件音量：DSD 透传/原生路径不适用（那里没有浮点样本可乘），
        // 这是位完美的正确行为，不该绕过。
        if(!(dsd&&dsdMode!=0)){auto samples=(float*)buffer;float g=volume.load()*gainLinear;if(g!=1.f)for(size_t i=0;i<n/4;++i)samples[i]*=g;}
        // 淡入淡出只作用于 PCM 浮点样本：DSD 是位流，乘系数会破坏它。
        if(!(dsd&&dsdMode!=0)){
            int frames=(int)(n/(channels*4));
            applyFade((float*)buffer,(size_t)frames);
        }
        return length;
    }
    static DWORD CALLBACK wasapiProc(void* p,DWORD n,void* user){return ((Engine*)user)->pull(p,n);}
    static DWORD CALLBACK asioProc(BOOL,DWORD,void* p,DWORD n,void* user){return ((Engine*)user)->pull(p,n);}
    static void CALLBACK wasapiNotify(DWORD reason,DWORD dev,void* user){auto e=(Engine*)user;if((int)dev==e->device&&(reason==BASS_WASAPI_NOTIFY_DISABLED||reason==BASS_WASAPI_NOTIFY_FAIL)){e->deviceGone=true;e->failed=true;}}
    static void CALLBACK asioNotify(DWORD,void* user){((Engine*)user)->failed=true;}
    bool nextBlock(){uint32_t n=0;worker->read(&n,4);if(!n)return false;if(n>16*1024*1024)throw std::runtime_error("无效 DSD 数据块");pending.resize(n);worker->read(pending.data(),n);pendingOffset=0;return true;}
    static DWORD CALLBACK pcmRead(HSTREAM,void* out,DWORD length,void* user){
        auto e=(Engine*)user;size_t count=0;
        try{while(count<length&&!e->quit){if(e->pendingOffset>=e->pending.size()&&!e->nextBlock())break;auto n=std::min<size_t>(length-count,e->pending.size()-e->pendingOffset);memcpy((uint8_t*)out+count,e->pending.data()+e->pendingOffset,n);e->pendingOffset+=n;count+=n;}}
        catch(const std::exception& ex){e->setFailure(ex.what());e->failed=true;}
        return (DWORD)count | (count<length?BASS_STREAMPROC_END:0);
    }
    void produce(){
        try{
            if(dsd&&dsdMode!=0){
                std::vector<uint8_t> carry;std::vector<float> dop;
                while(!quit&&nextBlock()){
                    // 频谱在变成 DoP 浮点/裸位流之前取：这里是真正的 DSD 位流，解调后可读；
                    // 而 push() 出去的那份（DoP 伪样本或原始字节）对 FFT 没有意义。
                    if(dsdMode==2){
                        feedDsdSpectrum(pending.data(),pending.size(),producedBytes);
                        producedBytes+=push(pending.data(),pending.size());
                        continue;
                    }
                    const uint64_t dopBase=producedBytes+(uint64_t)carry.size()*2;
                    feedDsdSpectrum(pending.data(),pending.size(),dopBase);
                    carry.insert(carry.end(),pending.begin(),pending.end());auto frames=carry.size()/(channels*2);
                    dop.resize(frames*channels);pack_dop(carry.data(),dop.data(),frames,channels,dopMarker);
                    producedBytes+=push((uint8_t*)dop.data(),dop.size()*4);
                    carry.erase(carry.begin(),carry.begin()+frames*channels*2);
                }
            }else{
                std::vector<uint8_t> data(65536-65536%frameSize());
                while(!quit){DWORD n=BASS_ChannelGetData(mixer?mixer:source,data.data(),(DWORD)data.size());if(n==(DWORD)-1){if(BASS_ErrorGetCode()!=BASS_ERROR_ENDED)throw std::runtime_error("音频解码失败");break;}if(!n)break;
                    // 频谱取在把这段字节交给环形缓冲之前：这里拿到的是解码器刚产出的浮点样本，
                    // 还没乘音量和淡化，也不会和 pull() 抢同一个解码流。
                    // DSD 转 PCM 也走这条，此时样本同样是浮点，可以正常取频谱。
                    feedSpectrum((const float*)data.data(),n/(channels*4),producedBytes);
                    producedBytes+=push(data.data(),n);}
                if(!quit&&streamReader&&streamReader->stream){
                    std::string streamErr;
                    bool streamAborted=false;
                    {
                        std::lock_guard sl(streamReader->stream->mu);
                        streamAborted=streamReader->stream->aborted;
                        streamErr=streamReader->stream->error;
                    }
                    if(streamAborted&&!streamErr.empty())throw std::runtime_error(streamErr);
                }
            }
        }catch(const std::exception& ex){if(!quit){setFailure(ex.what());failed=true;}}
        ended=true;
    }
    void open(double position){
        offset.store(position,std::memory_order_relaxed);
        if(!streamReader){
            auto ext=fs::path(file).extension().wstring();std::transform(ext.begin(),ext.end(),ext.begin(),towlower);
            dsd=ext==L".dsf"||ext==L".dff"||ext==L".iso";
        }else{
            dsd=false;
        }
        if(dsd&&dsdMode==3)throw std::runtime_error("请选择 DSD 输出方式：原生 DSD、DoP 或转 PCM。");
        if(dsd&&dsdMode==2&&backend!=2)throw std::runtime_error("原生 DSD 需要选择 ASIO 厂商驱动。");
        if(dsd&&dsdMode==1&&backend==0)throw std::runtime_error("DoP 需要 WASAPI 独占或 ASIO。");
        if(dsd){
            worker=std::make_unique<Worker>();worker->start(file,track,dsdMode==0,pcmRate,position);
            auto info=worker->header;sourceRate=info.sourceRate;sourceChannels=info.channels;duration=info.duration;bits=1;
            channels=sourceChannels;rate=dsdMode==1?sourceRate/16:dsdMode==2?sourceRate:pcmRate;
            if(dsdMode==0)source=BASS_StreamCreate(rate,channels,BASS_SAMPLE_FLOAT|BASS_STREAM_DECODE,pcmRead,this);
        }else if(streamReader){
            static const BASS_FILEPROCS procs{streamCloseProc,streamLenProc,streamReadProc,streamSeekProc};
            source=BASS_StreamCreateFileUser(STREAMFILE_NOBUFFER,BASS_SAMPLE_FLOAT|BASS_STREAM_DECODE,&procs,streamReader.get());
            if(!source){
                std::string streamErr;
                if(streamReader->stream){
                    std::lock_guard sl(streamReader->stream->mu);
                    streamErr=streamReader->stream->error;
                }
                if(!streamErr.empty())throw std::runtime_error(streamErr);
                throw std::runtime_error("无法解码流媒体（BASS "+std::to_string(BASS_ErrorGetCode())+"）"+(pluginWarning.empty()?"":"；"+pluginWarning));
            }
            BASS_CHANNELINFO info{};BASS_ChannelGetInfo(source,&info);sourceRate=rate=info.freq;sourceChannels=channels=info.chans;bits=info.origres;
            double rawDur=BASS_ChannelBytes2Seconds(source,BASS_ChannelGetLength(source,BASS_POS_BYTE));
            duration=(std::isfinite(rawDur)&&rawDur>0.0)?rawDur:0.0;
            if(position>0&&!BASS_ChannelSetPosition(source,BASS_ChannelSeconds2Bytes(source,position),BASS_POS_BYTE))throw std::runtime_error("定位失败");
        }else{
            source=BASS_StreamCreateFile(FALSE,file.c_str(),0,0,BASS_UNICODE|BASS_SAMPLE_FLOAT|BASS_STREAM_DECODE|BASS_ASYNCFILE);
            if(!source)throw std::runtime_error("无法解码文件（BASS "+std::to_string(BASS_ErrorGetCode())+"）"+(pluginWarning.empty()?"":"；"+pluginWarning));
            BASS_CHANNELINFO info{};BASS_ChannelGetInfo(source,&info);sourceRate=rate=info.freq;sourceChannels=channels=info.chans;bits=info.origres;
            double rawDur=BASS_ChannelBytes2Seconds(source,BASS_ChannelGetLength(source,BASS_POS_BYTE));
            duration=(std::isfinite(rawDur)&&rawDur>0.0)?rawDur:0.0;
            if(position>0&&!BASS_ChannelSetPosition(source,BASS_ChannelSeconds2Bytes(source,position),BASS_POS_BYTE))throw std::runtime_error("定位失败");
        }
        if(channels>8||!channels)throw std::runtime_error("最多支持 8 个输出声道");
        if(backend==0){
            BASS_WASAPI_DEVICEINFO info{};if(!BASS_WASAPI_GetDeviceInfo(device,&info))throw std::runtime_error("音频设备已不可用");
            // DSD 的 DoP/原生通道有自己固定的率：共享模式的设备混合率会把它们覆盖成
            // 44.1/48k，输出就不再是 DSD。DoP 本来也不允许走共享（上面已拦）。
            if(dsd&&dsdMode!=0){
                if(channels>info.mixchans&&!downmix)throw std::runtime_error("设备声道不足，请确认混成立体声后重试。");
                if(downmix)channels=2;
            }else{
                rate=info.mixfreq;if(channels>info.mixchans&&!downmix)throw std::runtime_error("设备声道不足，请确认混成立体声后重试。");
                channels=info.mixchans;
            }
        }else if(!(dsd&&dsdMode!=0)){
            // WASAPI 独占先试请求率，设备不接受再退回源采样率；ASIO 在 Init 后回退。
            // 实际生效值经 luma_state 上报，设置页和日志里都看得到。
            if(forceRate&&backend==1&&forceRate!=rate){
                if(BASS_WASAPI_CheckFormat(device,forceRate,channels,BASS_WASAPI_EXCLUSIVE|BASS_WASAPI_EVENT)!=(DWORD)-1)rate=forceRate;
            }
            if(downmix)channels=2;
        }
        if(!(dsd&&dsdMode!=0)){
            mixer=BASS_Mixer_StreamCreate(rate,channels,BASS_SAMPLE_FLOAT|BASS_STREAM_DECODE|BASS_MIXER_END);
            if(!mixer||!BASS_Mixer_StreamAddChannel(mixer,source,BASS_MIXER_CHAN_DOWNMIX|BASS_MIXER_CHAN_NORAMPIN))throw std::runtime_error("无法配置 PCM 转换链路");
        }
        if(backend==2){
            // 上一会话可能还没被驱动真正回收：ALREADY 时沿用现有会话，但必须重新选设备并
            // 重新设率，否则 SetRate 会作用在旧设备/旧状态上，表现为"切了采样率不生效"。
            if(!BASS_ASIO_Init(device,BASS_ASIO_THREAD|BASS_ASIO_JOINORDER)){
                if(BASS_ASIO_ErrorGetCode()!=BASS_ERROR_ALREADY)throw std::runtime_error("ASIO 驱动无法打开："+std::to_string(BASS_ASIO_ErrorGetCode()));
                BASS_ASIO_SetDevice(device);
            }
            asio=true;
            BASS_ASIO_INFO info{};BASS_ASIO_GetInfo(&info);
            for(unsigned c=0;c<channels;++c)if(mapping[c]<0||mapping[c]>=(int)info.outputs)throw std::runtime_error("ASIO 输出通道不足或映射无效");
            if(dsd&&dsdMode==2&&!BASS_ASIO_SetDSD(TRUE))throw std::runtime_error("当前 ASIO 驱动不支持原生 DSD");
            // ASIO 支持哪些率只有 Init 之后才能查询：请求率可用就锁过去并重建混音器，
            // 不可可用则维持源采样率（混音器建时就已是源率，无需重建）。
            if(forceRate&&!(dsd&&dsdMode!=0)&&forceRate!=rate&&BASS_ASIO_CheckRate(forceRate)){
                rate=forceRate;
                mixer=BASS_Mixer_StreamCreate(rate,channels,BASS_SAMPLE_FLOAT|BASS_STREAM_DECODE|BASS_MIXER_END);
                if(!mixer||!BASS_Mixer_StreamAddChannel(mixer,source,BASS_MIXER_CHAN_DOWNMIX|BASS_MIXER_CHAN_NORAMPIN))throw std::runtime_error("无法配置 PCM 转换链路");
            }
            if(!BASS_ASIO_CheckRate(rate)||!BASS_ASIO_SetRate(rate))throw std::runtime_error("设备不支持当前采样率，请修改输出格式");
            // 个别驱动会接受 SetRate 却仍按自己的率跑：以驱动回报的率为准，
            // 否则界面显示 384k 而硬件实际还是 48k，等于在骗人。
            {
                double actual=BASS_ASIO_GetRate();
                if(actual>0&&std::fabs(actual-(double)rate)>0.5)rate=(uint32_t)std::llround(actual);
            }
            int first=mapping[0];
            if(!BASS_ASIO_ChannelEnable(FALSE,first,asioProc,this))throw std::runtime_error("ASIO 通道启用失败");
            for(unsigned c=1;c<channels;++c)if(!BASS_ASIO_ChannelJoin(FALSE,mapping[c],first))throw std::runtime_error("ASIO 通道映射失败");
            if(!BASS_ASIO_ChannelSetFormat(FALSE,first,dsd&&dsdMode==2?BASS_ASIO_FORMAT_DSD_MSB:BASS_ASIO_FORMAT_FLOAT))throw std::runtime_error("ASIO 数据格式不受支持");
            BASS_ASIO_SetNotify(asioNotify,this);latency=(double)BASS_ASIO_GetLatency(FALSE)/(dsd&&dsdMode==2?rate/8:rate);
            if(!(dsd&&dsdMode==2))deviceBits=asioFormatBits(BASS_ASIO_ChannelGetFormat(FALSE,first));
        }else{
            DWORD flags=backend==1?BASS_WASAPI_EXCLUSIVE|BASS_WASAPI_EVENT:0;
            if(BASS_WASAPI_CheckFormat(device,rate,channels,flags)==(DWORD)-1)throw std::runtime_error("设备不支持此采样率或声道，请选择兼容格式");
            // 优先 30ms：独占事件驱动下双缓冲约 45ms 的往返余量，能吸收调度抖动又仍算低延迟。
            // 15ms 在负载高的机器上必然欠载（pull() 只能补静音），所以退回档只在驱动拒绝时走。
            static constexpr float WASAPI_BUFFER_CANDIDATES[]={0.03f,0.05f,0.08f,0.15f};
            bool opened=false;DWORD code=0;
            for(float bufSec:WASAPI_BUFFER_CANDIDATES){
                bool tryLargerBuffer=false;
                for(int attempt=0;attempt<3&&!opened;++attempt){
                    if(attempt)Sleep(300);
                    if(BASS_WASAPI_Init(device,rate,channels,flags,bufSec,0,wasapiProc,this)){opened=true;break;}
                    code=BASS_ErrorGetCode();
                    if(code==BASS_ERROR_WASAPI_BUFFER){tryLargerBuffer=true;break;}
                    if(code!=BASS_ERROR_BUSY)break;
                }
                if(opened||!tryLargerBuffer)break;
            }
            if(!opened){
                if(code==BASS_ERROR_BUSY)throw std::runtime_error("音频设备被其他程序占用，或存在残留的独占会话（46）。\n可切换共享模式播放；或重启 Windows 音频服务/重新插拔设备后恢复独占。");
                throw std::runtime_error("无法取得音频设备（"+std::to_string(code)+"）");
            }
            wasapi=true;BASS_WASAPI_INFO info{};BASS_WASAPI_GetInfo(&info);
            deviceBits=wasapiFormatBits(info.format);
            if(dsd&&dsdMode==1&&(info.format==BASS_WASAPI_FORMAT_8BIT||info.format==BASS_WASAPI_FORMAT_16BIT))throw std::runtime_error("DoP 输出至少需要 24 位设备格式");
            // BASS_WASAPI_GetInfo::buflen 是单个浮点回调缓冲的字节数；事件驱动独占模式双缓冲交替，
            // 任意时刻硬件队列里的平均未播时长约为 1.5 个缓冲。
            const double bufferFactor=(info.initflags&BASS_WASAPI_EXCLUSIVE)?1.5:1.0;
            latency=((double)info.buflen/(rate*channels*4))*bufferFactor;
            BASS_WASAPI_SetNotify(wasapiNotify,this);
        }
        // 声道数到这里才最终定下（共享模式会改成设备混音声道，downmix 会降到 2），
        // 所以 DSD 解调窗口要在这之后、起解码线程之前准备好。
        setupDsdSpectrum();
        producer=std::thread([this]{produce();});
        auto deadline=GetTickCount64()+15000;
        while(head<rate*frameSize()/(dsd&&dsdMode==2?80:10)&&!ended&&!failed){
            // 被更新的 open 或 stop 取代时立刻退出：预缓冲最长 15s，硬等会把新的一次开启
            // （还有所有抢 lifecycleGate 的调用）一起拖住。
            if(superseded())throw std::runtime_error("已取消");
            if(GetTickCount64()>deadline)throw std::runtime_error("音频预缓冲超时");
            Sleep(2);
        }
        if(failed){const std::string why=failureSnapshot();throw std::runtime_error(why.empty()?"设备初始化失败":why);}
    }
    void resume(){activate();bool ok=asio?BASS_ASIO_Start(0,0):BASS_WASAPI_Start();if(!ok)throw std::runtime_error("音频设备启动失败");playing=true;}
    // 真 seek：只重建解码器，不释放也不重新 acquire 输出设备。
    // 独占模式下整首重开会让设备被别的程序抢走，拖进度条尤其明显。
    struct SeekGuard{
        std::atomic<bool>& flag;
        explicit SeekGuard(std::atomic<bool>& f):flag(f){flag.store(true,std::memory_order_release);}
        ~SeekGuard(){flag.store(false,std::memory_order_release);}
    };
    void seek(double target){
        if(!std::isfinite(target))throw std::runtime_error("无效的播放位置");
        double p=playable();
        if(p>0.0)target=std::clamp(target,origin,std::max(origin,p-.02));
        else target=std::max(origin,target);
        if(quit||failed)throw std::runtime_error("播放已停止，无法定位");
        SeekGuard guard(seeking);
        quit=true;
        if(worker)worker->cancel();
        if(producer.joinable())producer.join();
        // 丢掉上一段残留数据，重新对齐读写指针；否则会把 seek 前后的音频拼在一起。
        head.store(0);tail.store(0);played.store(0);producedBytes=0;ended.store(false);underruns.store(0);
        pending.clear();pendingOffset=0;pending.resize(0);
        dopMarker=false;
        resetSpectrum();
        quit=false;
        offset.store(target,std::memory_order_release);
        if(dsd){
            // DSD 管道不可 seek：只能重启解码工作进程从目标位置重扫（DST 会比较慢）。
            worker=std::make_unique<Worker>();worker->start(file,track,dsdMode==0,pcmRate,target);
            if(dsdMode==0&&source){BASS_StreamFree(source);source=BASS_StreamCreate(rate,channels,BASS_SAMPLE_FLOAT|BASS_STREAM_DECODE,pcmRead,this);}
        }else{
            if(!BASS_ChannelSetPosition(source,BASS_ChannelSeconds2Bytes(source,target),BASS_POS_BYTE))
                throw std::runtime_error("定位失败");
        }
        producer=std::thread([this]{produce();});
        auto deadline=GetTickCount64()+15000;
        size_t want=(size_t)(rate*frameSize()/(dsd&&dsdMode==2?80:10));
        while(head<want&&!ended&&!failed){
            // stop / 更新的 open 已经接管：别再等，把锁让出去。
            if(cancelled())break;
            if(GetTickCount64()>deadline)break;
            Sleep(2);
        }
        {
            const std::string why=failureSnapshot();
            if(failed)throw std::runtime_error(why.empty()?"定位后无法继续播放":why);
        }
        if(head<want&&!ended){
            // 预缓冲没等到：设备已经被 Stop（静音）但解码还没跟上。不能装作还在播——
            // 标记失败，让状态轮询把输出交还网页那一路，用户至少能听见声音、看到错误。
            setFailure("定位后预缓冲超时");
            failed=true;
            throw std::runtime_error("定位后预缓冲超时");
        }
    }
    // cue 曲目的可播时长：limit 是绝对秒，<=0 时取整轨长度。
    double playable()const{return limit>0?(duration>0?std::min(limit,duration):limit):duration;}
    // 进度条长度：cue 曲目只覆盖自己那一段，不是整轨长度。
    double span()const{return std::max(0.0,playable()-origin);}
    bool atLimit()const{
        if(limit<=0)return false;
        double bytesPerSecond=streamBytesPerSecond();
        uint64_t total=(uint64_t)std::llround(std::max(0.0,(playable()-offset.load(std::memory_order_acquire))*bytesPerSecond)/frameSize())*frameSize();
        return played.load()>=total;
    }
    // position 相对播放起点上报，UI 才能把 cue 曲目的进度条当成 0→Duration。
    double position()const{
        double bytesPerSecond=streamBytesPerSecond();
        double raw=offset.load(std::memory_order_acquire)+(bytesPerSecond>0.0?played.load()/bytesPerSecond:0.0)-(playing?latency:0.0);
        double s=span();
        if(!(s>0.0))return std::max(0.0,raw-origin);
        return std::clamp(raw-origin,0.0,s);
    }
};
static std::shared_ptr<Engine> engine;

static int openEngineInternal(std::unique_ptr<Engine> next,double position,double fadeIn,char* errBuf,int errCap){
    ensureCom();
    // 先占号再抢锁：等 lifecycleGate 的这段时间里如果被 stop 或更新的 open 取代，这次开启就该作废，
    // 否则它会白白占住独占设备，最后还把自己发布成「当前引擎」。
    next->ticket=++engineTicket;
    std::lock_guard lifecycleLock(lifecycleGate);
    std::shared_ptr<Engine> prev;
    {
        std::lock_guard ptrLock(enginePtrMutex);
        prev=std::move(engine);
    }
    if(prev){
        const bool wasWasapi=prev->wasapi,wasAsio=prev->asio;
        prev.reset();
        for(int i=0;i<20;++i){
            bool busy=(wasWasapi&&BASS_WASAPI_IsStarted())||(wasAsio&&BASS_ASIO_IsStarted());
            if(!busy)break;
            Sleep(10);
        }
    }
    try{
        next->open(position);
        next->fadeSeconds=std::clamp((float)(std::isfinite(fadeIn)?fadeIn:0.0),0.f,5.f);
        // 预缓冲期间已被取代：不启动设备、不发布。unique_ptr 析构会 stop()，把刚拿到的设备还回去。
        if(next->superseded()){
            setLastError("已取消");
            writeErrBuf(errBuf,errCap,"已取消");
            return 0;
        }
        std::shared_ptr<Engine> active=std::move(next);
        active->resume();
        bool published=false;
        {
            std::lock_guard ptrLock(enginePtrMutex);
            // stop() 在拿锁之前就递增了序号，所以这一下重判必须和发布放在同一把锁里。
            if(active->ticket==engineTicket.load(std::memory_order_acquire)){
                engine=active;
                published=true;
            }
        }
        if(!published){
            setLastError("已取消");
            writeErrBuf(errBuf,errCap,"已取消");
            return 0;
        }
        setLastError("");
        writeErrBuf(errBuf,errCap,"");
        return 1;
    }catch(const std::exception& e){
        setLastError(e.what());
        writeErrBuf(errBuf,errCap,e.what());
        return 0;
    }
}

API int luma_init(const wchar_t* directory){ensureCom();std::lock_guard lock(lifecycleGate);try{appDir=directory;SetDllDirectoryW(directory);BASS_SetConfig(BASS_CONFIG_UNICODE,TRUE);BASS_SetConfig(BASS_CONFIG_UPDATEPERIOD,0);BASS_SetConfig(BASS_CONFIG_DEV_NONSTOP,1);if(!BASS_Init(0,44100,0,nullptr,nullptr)&&BASS_ErrorGetCode()!=BASS_ERROR_ALREADY)throw std::runtime_error("BASS 初始化失败");
    // 插件缺失时 BASS 只会在播放那一步报“无法解码”，把缺的 DLL 名字留在这里更像实话。
    std::string missing;
    for(auto name:{L"bassflac.dll",L"bassape.dll",L"bassalac.dll",L"bassopus.dll",L"basswv.dll",L"bassdsd.dll"}){
        auto p=BASS_PluginLoad((appDir/name).c_str(),BASS_UNICODE);
        if(p)plugins.push_back(p);
        else missing+=(missing.empty()?"":"、")+utf8(name);
    }
    if(!missing.empty())pluginWarning="缺少解码插件："+missing;
    initialized=true;return 1;}catch(const std::exception& e){setLastError(e.what());return 0;}}
API const char* luma_error(){std::lock_guard lock(errorMutex);resultText=errorText;return resultText.c_str();}
API const char* luma_devices(){ensureCom();std::lock_guard lock(lifecycleGate);std::ostringstream o;o<<"[";bool comma=false;BASS_WASAPI_DEVICEINFO d{};for(int i=0;BASS_WASAPI_GetDeviceInfo(i,&d);++i){if(!(d.flags&BASS_DEVICE_ENABLED)||(d.flags&(BASS_DEVICE_INPUT|BASS_DEVICE_LOOPBACK)))continue;if(comma)o<<",";comma=true;o<<"{\"index\":"<<i<<",\"backend\":1,\"name\":"<<quote(d.name?d.name:"")<<",\"id\":"<<quote(d.id?d.id:"")<<",\"default\":"<<((d.flags&BASS_DEVICE_DEFAULT)?"true":"false")<<",\"channels\":"<<d.mixchans<<",\"rate\":"<<d.mixfreq<<"}";}BASS_ASIO_DEVICEINFO a{};for(int i=0;BASS_ASIO_GetDeviceInfo(i,&a);++i){if(comma)o<<",";comma=true;o<<"{\"index\":"<<i<<",\"backend\":2,\"name\":"<<quote(a.name?a.name:"")<<",\"id\":"<<quote(a.driver?a.driver:"")<<",\"default\":false,\"channels\":0,\"rate\":0}";}o<<"]";resultText=o.str();return resultText.c_str();}

API uint32_t luma_stream_create(double expectedLength){
    uint64_t len=(std::isfinite(expectedLength)&&expectedLength>0.0)?(uint64_t)std::llround(expectedLength):0;
    auto stream=std::make_shared<ProgressiveStream>(len);
    std::lock_guard lock(streamMapMutex);
    uint32_t id=nextStreamId++;
    if(id==0)id=nextStreamId++;
    streamMap[id]=std::move(stream);
    return id;
}
API int luma_stream_push(uint32_t streamId,const uint8_t* data,uint32_t length){
    std::shared_ptr<ProgressiveStream> stream;
    {
        std::lock_guard lock(streamMapMutex);
        auto it=streamMap.find(streamId);
        if(it==streamMap.end())return 0;
        stream=it->second;
    }
    stream->push(data,length);
    return 1;
}
API int luma_stream_push_at(uint32_t streamId,double offset,const uint8_t* data,uint32_t length){
    if(!std::isfinite(offset)||offset<0.0)return 0;
    std::shared_ptr<ProgressiveStream> stream;
    {
        std::lock_guard lock(streamMapMutex);
        auto it=streamMap.find(streamId);
        if(it==streamMap.end())return 0;
        stream=it->second;
    }
    stream->pushAt((uint64_t)std::llround(offset),data,length);
    return 1;
}
API void luma_stream_finish(uint32_t streamId){
    std::shared_ptr<ProgressiveStream> stream;
    {
        std::lock_guard lock(streamMapMutex);
        auto it=streamMap.find(streamId);
        if(it==streamMap.end())return;
        // 不在这里 erase：播完之后回拖到已裁剪的区域仍要靠这条会话取 Range，
        // 条目由 abort（切歌/停止/关闭）统一释放。
        stream=it->second;
    }
    if(stream)stream->finish();
}
API void luma_stream_fail(uint32_t streamId,const char* error){
    std::shared_ptr<ProgressiveStream> stream;
    {
        std::lock_guard lock(streamMapMutex);
        auto it=streamMap.find(streamId);
        if(it==streamMap.end())return;
        // 同上：错误要能被随后赶到的 luma_open_stream 读到，条目由 abort 统一释放。
        stream=it->second;
    }
    if(stream)stream->fail(error?error:"流媒体下载失败");
}
// 已下载但还没被解码器消费的字节数。Node 侧据此 res.pause()/resume() 做背压，
// 否则 CDN 比播放快几百倍时整首都会先灌进内存。
API double luma_stream_backlog(uint32_t streamId){
    std::shared_ptr<ProgressiveStream> stream;
    {
        std::lock_guard lock(streamMapMutex);
        auto it=streamMap.find(streamId);
        if(it==streamMap.end())return 0.0;
        stream=it->second;
    }
    const uint64_t consumed=stream->consumed.load(std::memory_order_relaxed);
    uint64_t downloaded=0;
    {std::lock_guard sl(stream->mu);downloaded=stream->seqEndLocked();}
    return (double)(downloaded>consumed?(downloaded-consumed):0);
}
API void luma_stream_abort(uint32_t streamId){
    std::shared_ptr<ProgressiveStream> stream;
    {
        std::lock_guard lock(streamMapMutex);
        auto it=streamMap.find(streamId);
        if(it==streamMap.end())return;
        stream=std::move(it->second);
        streamMap.erase(it);
    }
    if(stream)stream->abort();
}
API const char* luma_stream_take_range_request(uint32_t streamId){
    std::shared_ptr<ProgressiveStream> stream;
    {
        std::lock_guard lock(streamMapMutex);
        auto it=streamMap.find(streamId);
        if(it==streamMap.end()){resultText.clear();return resultText.c_str();}
        stream=it->second;
    }
    std::lock_guard sl(stream->mu);
    // finished 也要放行：播完之后的回拖需要它补回已裁剪的片段。
    if(!stream->hasPendingRange||stream->aborted||stream->rangeUnsupported){
        resultText.clear();
        return resultText.c_str();
    }
    stream->hasPendingRange=false;
    resultText=std::to_string(stream->pendingRangeOffset)+" "+std::to_string(stream->pendingRangeLength);
    return resultText.c_str();
}
API void luma_stream_mark_range_unsupported(uint32_t streamId){
    std::shared_ptr<ProgressiveStream> stream;
    {
        std::lock_guard lock(streamMapMutex);
        auto it=streamMap.find(streamId);
        if(it==streamMap.end())return;
        stream=it->second;
    }
    {
        std::lock_guard sl(stream->mu);
        stream->rangeUnsupported=true;
        stream->hasPendingRange=false;
    }
    stream->cv.notify_all();
}

// 每次新开都从静音淡入：上一首暂停/停止后增益会停在 0，不重置就是整首无声。
API int luma_open(const wchar_t* file,int track,int backend,int device,int mode,int pcmRate,int forceRate,int downmix,const int* map,float volume,double position,double limit,float gainLinear,double cueStart,double fadeIn){
    try{
        auto next=std::make_unique<Engine>();
        next->file=file;next->track=track;next->backend=backend;next->device=device;next->dsdMode=mode;
        next->pcmRate=pcmRate;next->forceRate=forceRate;next->downmix=downmix!=0;next->volume=volume;
        next->gainLinear=(std::isfinite(gainLinear)&&gainLinear>0)?std::clamp(gainLinear,0.01f,4.f):1.f;
        next->limit=std::isfinite(limit)?limit:0;
        next->origin=next->limit>0&&std::isfinite(cueStart)?std::clamp(cueStart,0.0,next->limit):0;
        if(map){for(int i=0;i<8;++i){next->mapping[i]=map[i];for(int j=0;j<i;++j)if(map[i]==map[j])throw std::runtime_error("通道映射不能重复");}}
        return openEngineInternal(std::move(next),position,fadeIn,nullptr,0);
    }catch(const std::exception& e){
        setLastError(e.what());
        return 0;
    }
}
API int luma_open_stream(uint32_t streamId,int backend,int device,int mode,int pcmRate,int forceRate,int downmix,const int* map,float volume,double position,double limit,float gainLinear,double cueStart,double fadeIn,char* errBuf,int errCap){
    try{
        std::shared_ptr<ProgressiveStream> stream;
        {
            std::lock_guard lock(streamMapMutex);
            auto it=streamMap.find(streamId);
            if(it!=streamMap.end()){
                // 完成/失败可能早于这次调用发生（小文件 + 快 CDN）：条目一直留着，这里照样能找到。
                stream=it->second;
            }
        }
        if(!stream)throw std::runtime_error("流媒体会话已失效或已取消");
        auto next=std::make_unique<Engine>();
        next->streamReader=std::make_unique<StreamReader>();
        next->streamReader->stream=std::move(stream);
        // 取消信号指向引擎自己的 quit：seek/stop 置位后，阻塞中的读/定位立刻返回。
        next->streamReader->cancel=&next->quit;
        next->track=1;next->backend=backend;next->device=device;next->dsdMode=mode;
        next->pcmRate=pcmRate;next->forceRate=forceRate;next->downmix=downmix!=0;next->volume=volume;
        next->gainLinear=(std::isfinite(gainLinear)&&gainLinear>0)?std::clamp(gainLinear,0.01f,4.f):1.f;
        next->limit=std::isfinite(limit)?limit:0;
        next->origin=next->limit>0&&std::isfinite(cueStart)?std::clamp(cueStart,0.0,next->limit):0;
        if(map){for(int i=0;i<8;++i){next->mapping[i]=map[i];for(int j=0;j<i;++j)if(map[i]==map[j])throw std::runtime_error("通道映射不能重复");}}
        return openEngineInternal(std::move(next),position,fadeIn,errBuf,errCap);
    }catch(const std::exception& e){
        setLastError(e.what());
        writeErrBuf(errBuf,errCap,e.what());
        return 0;
    }
}
API int luma_pause(int pause){
    ensureCom();
    std::lock_guard lock(lifecycleGate);
    std::shared_ptr<Engine> e;
    {std::lock_guard ptrLock(enginePtrMutex);e=engine;}
    try{if(!e)return 0;e->activate();if(pause){if(e->asio)BASS_ASIO_Stop();else BASS_WASAPI_Stop(FALSE);e->playing=false;}else e->resume();return 1;}
    catch(const std::exception&ex){setLastError(ex.what());return 0;}
}
// 淡入淡出：目标增益 0..1，秒数为渐变时长；PCM 路径逐样本推进，DSD 位流不参与。
API int luma_fade(float target,double seconds){
    std::shared_ptr<Engine> e;
    {std::lock_guard ptrLock(enginePtrMutex);e=engine;}
    if(!e)return 0;e->fadeTarget=std::clamp(target,0.f,1.f);e->fadeSeconds=std::clamp((float)seconds,0.f,5.f);return 1;
}
// 暂停前先淡出到 0：阻塞到渐变结束，随后的 Stop 才不会在满幅处切断。
API int luma_fade_wait(float target,double seconds){
    std::shared_ptr<Engine> e;
    {std::lock_guard ptrLock(enginePtrMutex);e=engine;}
    if(!e)return 0;e->fadeTarget=std::clamp(target,0.f,1.f);e->fadeSeconds=std::clamp((float)seconds,0.f,5.f);auto deadline=GetTickCount64()+(DWORD)(std::max(0.0,seconds)*1000+100);while(GetTickCount64()<deadline&&std::fabs(e->fade.load()-e->fadeTarget.load())>0.001f)Sleep(5);e->fade.store(e->fadeTarget.load());return 1;
}
// 真 seek：保留已取得的输出设备（含独占句柄），只重建解码器。
// 暂停状态下也能定位，播放状态保持不变。
API int luma_seek(double position){
    ensureCom();
    std::lock_guard lock(lifecycleGate);
    std::shared_ptr<Engine> e;
    {std::lock_guard ptrLock(enginePtrMutex);e=engine;}
    try{if(!e)return 0;bool wasPlaying=e->playing;if(wasPlaying){if(e->asio)BASS_ASIO_Stop();else BASS_WASAPI_Stop(FALSE);}e->seek(position);if(wasPlaying)e->resume();setLastError("");return 1;}
    catch(const std::exception&ex){setLastError(ex.what());return 0;}
}
// 停止后等驱动真正放手再返回：ASIO 和 WASAPI 独占的释放都是异步的，
// 立刻用新参数重开时会拿到旧会话（表现为切后端/切采样率后仍是旧值）。
API void luma_stop(){
    ensureCom();
    // 先占号再拿锁：卡在预缓冲里的 open 会看到序号变了而主动退出，stop 不用等它 15 秒。
    ++engineTicket;
    std::lock_guard lock(lifecycleGate);
    std::shared_ptr<Engine> prev;
    {std::lock_guard ptrLock(enginePtrMutex);prev=std::move(engine);}
    if(!prev)return;
    const bool wasWasapi=prev->wasapi,wasAsio=prev->asio;
    prev.reset();
    for(int i=0;i<20;++i){bool busy=(wasWasapi&&BASS_WASAPI_IsStarted())||(wasAsio&&BASS_ASIO_IsStarted());if(!busy)break;Sleep(10);}
    Sleep(30);
}
API void luma_volume(float v){
    std::shared_ptr<Engine> e;
    {std::lock_guard ptrLock(enginePtrMutex);e=engine;}
    if(e)e->volume=std::clamp(v,0.f,1.f);
}
// 可视化频谱：最近一帧 0..255 的 1024 个 bin，和网页 AnalyserNode 同量纲。
// DSD 透传走的是位流解调（feedDsdSpectrum），所以这里对 PCM 与 DSD 一视同仁。
//
// 返回 "<样本率> <1024 字节的 base64>"。没有引擎或还没攒出第一帧时返回空串，
// 前端据此保持上一帧，不伪造包络。
API const char* luma_spectrum(){
    std::shared_ptr<Engine> e;
    {std::lock_guard ptrLock(enginePtrMutex);e=engine;}
    if(!e||!e->spectrumValid.load(std::memory_order_acquire)){
        resultText.clear();return resultText.c_str();
    }
    const double bps=e->streamBytesPerSecond();
    const uint64_t playedNow=e->played.load(std::memory_order_acquire);
    const uint64_t latencyBytes=(bps>0.0&&e->playing)?(uint64_t)std::llround(std::max(0.0,e->latency)*bps):0;
    const uint64_t audibleByte=playedNow>latencyBytes?playedNow-latencyBytes:0;
    Engine::SpectrumFrame chosen{};
    bool found=false;
    {
        std::lock_guard frameLock(e->spectrumMutex);
        if(e->spectrumHistoryCount>0){
            for(size_t k=0;k<e->spectrumHistoryCount;++k){
                size_t idx=(e->spectrumWriteIdx+Engine::SPECTRUM_HISTORY_LEN-1-k)%Engine::SPECTRUM_HISTORY_LEN;
                const auto& cand=e->spectrumHistory[idx];
                if(cand.atPlayedBytes<=audibleByte||k+1==e->spectrumHistoryCount){
                    chosen=cand;
                    found=true;
                    break;
                }
            }
        }
    }
    if(!found){
        resultText.clear();return resultText.c_str();
    }
    std::ostringstream o;
    o<<chosen.rate<<' '<<base64Bytes(chosen.bins.data(),chosen.bins.size());
    resultText=o.str();return resultText.c_str();
}
API const char* luma_state(){
    std::shared_ptr<Engine> ePtr;
    {std::lock_guard ptrLock(enginePtrMutex);ePtr=engine;}
    if(!ePtr){resultText="{}";return resultText.c_str();}
    auto&e=*ePtr;
    // WASAPI/ASIO 的通知回调只置 failed/deviceGone，不写 failure。设备被拔掉或驱动重置时
    // 必须给出可读原因，否则设置页看不到故障，前端也无法说明为什么退回网页通路。
    const std::string failureSnapshot=e.failureSnapshot();
    const std::string failureText=failureSnapshot.empty()&&e.failed?"输出设备已断开或音频驱动中断":failureSnapshot;
    bool done=!e.seeking.load(std::memory_order_acquire)&&((e.ended&&e.head==e.tail)||e.atLimit());
    std::ostringstream o;o<<"{\"playing\":"<<(e.playing?"true":"false")<<",\"ended\":"<<(done?"true":"false")<<",\"failed\":"<<(e.failed?"true":"false")<<",\"error\":"<<quote(failureText)<<",\"position\":"<<e.position()<<",\"duration\":"<<e.span()<<",\"sourceRate\":"<<e.sourceRate<<",\"sourceChannels\":"<<e.sourceChannels<<",\"rate\":"<<e.rate<<",\"channels\":"<<e.channels<<",\"bits\":"<<e.bits<<",\"deviceBits\":"<<e.deviceBits<<",\"dsd\":"<<(e.dsd?"true":"false")<<",\"mode\":"<<e.dsdMode<<",\"backend\":"<<e.backend<<",\"underruns\":"<<e.underruns<<",\"gain\":"<<e.gainLinear<<",\"latencyMs\":"<<(e.latency*1000.0)<<",\"deviceGone\":"<<(e.deviceGone?"true":"false")<<"}";resultText=o.str();return resultText.c_str();}
API void luma_shutdown(){
    ensureCom();
    // 先作废在途 open/seek，再释放设备：否则它们会在 shutdown 之后把引擎重新发布出来。
    ++engineTicket;
    std::vector<std::shared_ptr<ProgressiveStream>> activeStreams;
    {
        std::lock_guard sl(streamMapMutex);
        for(auto& kv:streamMap)activeStreams.push_back(std::move(kv.second));
        streamMap.clear();
    }
    for(auto& s:activeStreams)if(s)s->abort();
    std::lock_guard lock(lifecycleGate);
    std::shared_ptr<Engine> prev;
    {std::lock_guard ptrLock(enginePtrMutex);prev=std::move(engine);}
    prev.reset();
    for(auto p:plugins)BASS_PluginFree(p);
    plugins.clear();BASS_Free();initialized=false;
}
// 测试入口：位深映射是纯函数，设备不在场也要能回归。
API int luma_format_bits(int api,DWORD format){return api==0?wasapiFormatBits(format):asioFormatBits(format);}
