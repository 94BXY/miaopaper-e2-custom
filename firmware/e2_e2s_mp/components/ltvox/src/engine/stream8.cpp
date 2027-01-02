#ifdef _MSC_VER
#define __attribute__(x)
#define __builtin_expect(x,y) (x)
#endif
#include "stream8.h"
#include "tri_voice.h"
#include "core/chotu8.h"
#include "text8.h"
#include "esp_timer.h"
#ifdef CH8_C3_STAGED
#include "c3_arena.h"
#include "esp_timer.h"
#endif

#if !defined(CH8_RING) || CH8_DMA_FRAMES != 1
#error This streaming component requires CH8_RING and CH8_DMA_FRAMES=1
#endif
#ifdef CH8_REPLAY_COUNTER
extern "C" unsigned ch8_replays;
#endif
#ifdef CH8_COUNT
extern void ch8_count_dot(int,uintptr_t);
extern void ch8_count_scalar(int);
extern void ch8_count_stage(int,int,int,int);
extern void ch8_count_frame(const Ch8Frame*);
extern void ch8_count_pcm(const int32_t*);
#endif
#include "core/acoustic8.h"

extern "C" const uint8_t *ch8_speaker01,*ch8_speaker02,*ch8_speaker03;
// Stage accounting (S3 port): accumulated microseconds per phase, reset by the
// probe before each utterance. ac = acoustic encoder, vocnet = vocoder net,
// render = ISTFT/overlap-add. The rest of the wall time is the text front end.
extern "C" {
int64_t ch8_us_ac=0, ch8_us_vocnet=0, ch8_us_render=0;
int64_t ch8_us_proj=0, ch8_us_pr=0, ch8_us_blk=0;
int64_t ch8_us_nrm=0, ch8_us_res=0;
int32_t ch8_nw[5]={0,0,0,0,0};
long long ch8_us_dot=0;
/* 诊断钩子（可选）：每个解码帧送出前回调一次，供主机侧统计帧内容。
 * weak 引用，未实现时开销只有一次判空。 */
void ch8_dbg_frame(const void* v) __attribute__((weak));
}
namespace {
using namespace ch8;
struct VoiceTable {
    const uint8_t* data;
    const char* magic;
};
// ESP32-S3 port: voice blobs live in a flash mapping bound at run time, so the
// table cannot be constexpr. ch8_bind_speakers() fills the pointers once the
// region is mapped (assets_bind.c -> ltvox_bind_assets()).
VoiceTable voices[]={
    {nullptr,"LV16S201"}, {nullptr,"LV16S202"}, {nullptr,"LV16S203"}
};
const VoiceTable* selected=&voices[0];
} // namespace
extern "C" void ch8_bind_speakers(const uint8_t* a,const uint8_t* b,const uint8_t* c) {
    if(a)voices[0].data=a;
    if(b)voices[1].data=b;
    if(c)voices[2].data=c;
}
int ch8_voice_select(unsigned id) {
    if(id<1 || id>sizeof(voices)/sizeof(voices[0]))return -1;
    selected=&voices[id-1];
    return 0;
}
#if CH8_TRI_LIVE
#if !defined(CH8_C3_FLOW) || !defined(CH8_C3_WIDE)
#error CH8_TRI_LIVE requires the C3 flow and wide decoder
#endif
extern "C" unsigned ch8_voice_pending(void) __attribute__((weak));
extern "C" bool ch8_voice_can_switch(unsigned) __attribute__((weak));
extern "C" void ch8_voice_applied(unsigned,unsigned) __attribute__((weak));
namespace {
struct LiveContext {
    const void* lex;
    size_t lex_bytes;
    const char* text;
    size_t length;
    unsigned offset,changes,last;
    void notify(unsigned id,unsigned frames){
        last=offset+frames*200u;
        ++changes;
        if(ch8_voice_applied)ch8_voice_applied(id,last);
    }
};
LiveContext live;
}
void ch8_voice_reset(){live={};}
unsigned ch8_voice_changes(){return live.changes;}
unsigned ch8_voice_offset(){return live.last;}
void ch8_voice_context(const void* lex,size_t lex_bytes,const char* text,
                       size_t length,unsigned offset,unsigned command){
    live.lex=lex;live.lex_bytes=lex_bytes;live.text=text;live.length=length;live.offset=offset;
    if(command)live.notify(command,0);
}
#endif
namespace {
constexpr size_t BANK=sizeof(Encoded)*PHONES;
#ifdef CH8_C3_FLOW
constexpr size_t PREFIX=BANK+C3_WIDE_BYTES;
/* S3 的声码器走窄路径，sizeof(VocScratch)=26060 不是 8 的倍数，而暂存区长度
 * 必须 16 对齐（C3_FLOW_SCRATCH%16==0），所以把 VocScratch 的基址向下取整到
 * alignof(VocScratch)，让它落在暂存区尾部以内。 */
constexpr size_t VOC_BASE=(BANK+C3_FLOW_SCRATCH-sizeof(VocScratch))&~size_t(alignof(VocScratch)-1);
static_assert(VOC_BASE%alignof(VocScratch)==0);
static_assert(VOC_BASE+sizeof(VocScratch)<=BANK+C3_FLOW_SCRATCH);
static_assert(BANK+sizeof(Wide)<=VOC_BASE+sizeof(VocScratch)-sizeof(AcousticTemp));
static_assert(BANK+C3_FLOW_SCRATCH-sizeof(AcousticTemp)>=CH8_PLAN_MAX);
#else
constexpr size_t PREFIX=BANK+sizeof(VocScratch);
constexpr size_t VOC_BASE=BANK;
#endif
#ifdef CH8_C3_STAGED
static_assert(BANK==C3_BANK_BYTES && sizeof(Frame)==78);
#ifdef CH8_C3_FLOW
#include "flow_state.inc"
#else
static_assert(CH8_WIDE_BYTES<=C3_FRAME_BASE);
// Input frames occupy the end of the future PCM region. After t frames
// the writer ends at 400*t. The next encoder batch still needs t-1,
// which starts at 103040+78*(t-1), strictly ahead for all t < 320.
static_assert(400*(C3_FRAMES-1) <= C3_FRAME_BASE+78*(C3_FRAMES-2));
struct FrameBank {
    Frame f[C3_FRAMES];
    static void* operator new(size_t,void* p)noexcept{return p;}
};
struct Stream;
struct Stage {
    FrameBank* bank;
    Stream* ctx;
    int count,chunks;
    uint16_t end[C3_FRAMES];
    int64_t started;
};
static Stage stage;
#endif
#endif
static_assert(PREFIX%8==0 && PREFIX>=CH8_PLAN_MAX && alignof(VocScratch)<=8,
              "P8 must fit before the persistent streaming state");
static_assert(PREFIX-sizeof(AcousticTemp)>=CH8_PLAN_MAX && alignof(AcousticTemp)<=4,
              "projection scratch would overlap an unconsumed P8 record");
struct LongTail {
    Frame data[64];
    static void* operator new(size_t,void* p)noexcept{return p;}
};
struct Stream {
    AcousticModel a;
#ifdef CH8_C3_STAGED
    // The decoder's scratch is dead when rendering begins. Reuse it for
    // frequently read vocoder constants without reducing the PCM limit.
    struct RenderTables {
        I damp[257],win[400],pulse[1025];
        static void* operator new(size_t,void* p)noexcept{return p;}
        template<size_t N> static void stage_table(I (&out)[N],const I*& src){
            const volatile I* from=src;
            for(size_t i=0;i<N;++i)out[i]=from[i];
            src=out;
        }
        void fill(VocModel& v){
            stage_table(damp,v.damp);
            stage_table(win,v.win);
            stage_table(pulse,v.pulse);
        }
    };
    static_assert(sizeof(RenderTables)<=sizeof(AcousticWork));
    union { AcousticWork aw; RenderTables tables; };
    Stream():aw{} {}
#else
    AcousticWork aw;
#endif
    VocModel v;
    VocState vs;
    uint8_t* shared;
    Frame short_tail[16],ring[FRAME_RING],join[2];
    Ch8PcmSink write;
    void* user;
    int accepted,pending;
#ifdef CH8_C3_FLOW
    #include "flow_batch.inc"
#endif
    #include "decoder_ring.inc"
    static void* operator new(size_t,void* p)noexcept{return p;}
    void acoustic_phase(){
        aw.work=new(shared+sizeof(VocScratch)-sizeof(AcousticTemp)) AcousticTemp;
    }
#ifndef CH8_C3_STAGED
    bool tick(bool drain=false){
        int ready=accepted-vs.time-(drain?0:1);
        while(ready>0 && (drain||ready>=4||vs.time<2)){
            auto& vw=*new(shared) VocScratch;
            int n=imin(ready,4);
            const int64_t t_net=esp_timer_get_time();
            vw.network(v,vs,ring,accepted,n);
            ch8_us_vocnet+=esp_timer_get_time()-t_net;
            for(int i=0;i<n;++i){
                const int64_t t_ren=esp_timer_get_time();
                const H* pcm=vw.render(v,vs,i);
                ch8_us_render+=esp_timer_get_time()-t_ren;
                if(write(user,pcm,200))return false;
            }
            acoustic_phase();
            ready-=n;
        }
        return true;
    }
#endif
    bool feed(const Frame& f) {
        if(accepted>=1000000)return false;
#ifdef CH8_COUNT
        ch8_count_frame(&f);
#endif
        if(ch8_dbg_frame)ch8_dbg_frame(f.v);
        ring[accepted%FRAME_RING]=f;
        ++accepted;
#ifdef CH8_C3_FLOW
        return flow_feed(f);
#elif defined(CH8_C3_STAGED)
        if(stage.count==C3_FRAMES){ch8_overflow=1;return false;}
        stage.bank->f[stage.count++]=f;
        return true;
#else
        return accepted<2 || tick();
#endif
    }
    bool output(const Frame& f){
        if(pending>0 && accepted){
            join[0]=ring[(accepted-1)%FRAME_RING];
            for(int j=0;j<pending;++j){
                I u=ratio(j+1,pending+1);
                for(int k=0;k<39;++k){
                    I y=mul(ONE-u,from10(join[0].v[k]))+mul(u,from10(f.v[k]));
                    if(k==1)y=-7_q;else if(k==2)y=-1.8_q;else if(k==38)y=-1.65_q;
                    else if(k>=3)y=mul(y,0.1_q);
                    join[1].v[k]=H(to10(y));
                }
                if(!feed(join[1]))return false;
            }
        }
        pending=0;
        return feed(f);
    }
    struct Part {
        uint16_t offset,n;
        int8_t lang,left,right,pause;
        bool read(Reader& r,int base){
            int l=r.integer(),a=r.integer(),b=r.integer(),p=r.integer(),count=r.integer();
            if(!r.ok||l<0||l>1||a< -1||a>12||b< -1||b>12||
               p<0||p>32||count<3||count>PHONES-base)return false;
            lang=int8_t(l);left=int8_t(a);right=int8_t(b);pause=int8_t(p);
            n=uint16_t(count);offset=uint16_t(base);
            return true;
        }
    };
    Part directory[CH8_TEXT_PARTS];
#if CH8_TRI_LIVE
    #include "tri_live.inc"
#endif
    int run(const void* p,size_t bytes,uint8_t* storage,Ch8PcmSink sink,void* who) {
        Reader r(p,bytes,"CH8P0001");
        int style=r.integer(),parts=r.integer();
        const bool own=p==storage;
        if(!r.ok || style<0 || style>3 || parts<1 || parts>(own?CH8_TEXT_PARTS:4096))return -1;
#ifdef CH8_C3_FLOW
        if(stage.count)return -5;
        ch8_flow_stage(2,parts);
#endif
        // Only a very long internal plan can overlap the (as yet unused)
        // vocoder scratch. Project it into compact records first. The
        // other plans still start the first span without waiting for
        // the remaining spans to be encoded.
        shared=storage+VOC_BASE;
        acoustic_phase();
        const bool staged=own && bytes>BANK;
#if CH8_TRI_LIVE
        live_staged=staged;
        live_style=style;
        live_storage=storage;
#endif
        int used=0;
        if(staged){
            for(int i=0;i<parts;++i){
                Part& part=directory[i];
                if(!part.read(r,used))return -1;
                auto* rows=r.take<Phone>(part.n);
                const int64_t t_ac=esp_timer_get_time();
                const bool ac_ok = r.ok &&
                    aw.select(a,style,part.lang,part.n,storage+used*sizeof(Encoded)) &&
                    aw.project(rows,true);
                ch8_us_ac+=esp_timer_get_time()-t_ac;
                ch8_us_proj+=esp_timer_get_time()-t_ac;
                if(!ac_ok)return -2;
                used+=part.n;
            }
            if(!r.done())return -1;
        }
        vs.reset();accepted=pending=0;write=sink;user=who;
        for(int i=0;i<parts;++i){
#if CH8_FLOW_SMOOTH && defined(CH8_C3_FLOW)
            // Drain confirmed frames before the next language's encoder.
            // Retain the last frame as lookahead, never reset the vocoder.
            if(i && stage.primed && stage.count>=5 && !flow_emit(false))return -5;
#endif
            Part& part=directory[staged?i:0];
            if(!staged && !part.read(r,0))return -1;
#if CH8_TRI_LIVE
            live_index=i;
            if(i){
                unsigned id=live_request();
                if(id&&!live_switch(id,false))return -4;
            }
#endif
            const int n=part.n;
#ifdef CH8_COUNT
            ch8_count_stage(0,n,part.lang,0);
#endif
            if(!aw.select(a,style,part.lang,n,storage+sizeof(Encoded)*part.offset))return -2;
            {
                const int64_t t_ac=esp_timer_get_time();
                const bool ac_ok = (staged || aw.project(r.take<Phone>(n),own)) && aw.prepare();
                ch8_us_ac+=esp_timer_get_time()-t_ac;
                ch8_us_proj+=esp_timer_get_time()-t_ac;
                if(!ac_ok)return -2;
            }
#ifdef CH8_C3_FLOW
            ch8_flow_stage(7,aw.total);
#endif
            pending=i?imax(0,nearest(part.pause*aw.cfg->pause)-4):0;
            // Borrow the unused tail only if neither encoded tokens nor
            // unread source records can touch it. External P8 is read-only.
            constexpr size_t edge=BANK-sizeof(LongTail);
            const size_t occupied=staged?used*sizeof(Encoded):n*sizeof(Encoded);
            const bool available=occupied<=edge && (staged||!own||bytes<=edge||!r.remain);
            auto* tail=available?(new(storage+edge) LongTail)->data:short_tail;
            if(!ring_segment(part.left,part.right,tail,available?64:16))return -5;
        }
        if(!accepted || !r.done())return -1;
#ifdef CH8_C3_FLOW
        if(!flow_emit(true) || vs.time!=accepted)return -5;
#elif defined(CH8_C3_STAGED)
        stage.end[stage.chunks++]=uint16_t(stage.count);
        stage.ctx=this;
#else
        if(!tick(true) || vs.time!=accepted)return -5;
#endif
        return 200*accepted;
    }
};
static_assert(alignof(Stream)<=8,"arena alignment");
#ifdef CH8_C3_STAGED
static_assert(PREFIX+sizeof(Stream)<=C3_WORK_BYTES,"C3 working area too small");
#endif
} // namespace
#ifdef CH8_C3_STAGED
void ch8_stage_begin(void) {
    stage.started=esp_timer_get_time();
#ifdef CH8_C3_FLOW
    stage.count=ch8_overflow=0;
    stage.primed=false;
    stage.vocoder=ch8_acoustic_us=0;
    // The arena belongs to the individual plan, bound below after validation.
    stage.bank=nullptr;
#else
    stage.count=stage.chunks=ch8_overflow=0;
    stage.bank=new(ch8_wide_buf+C3_FRAME_BASE) FrameBank;
#endif
    static_assert(C3_WORK_OFFSET>=3*144*PANEL);
    /* S3 上 ch8_voc_buf 只放 FlowHead（3,120 B），面板缓存未启用；
     * 容量给 0 让 cache_panel 直接返回源指针，杜绝越界写。 */
    bind_panel(ch8_voc_buf,0);
}
int ch8_stage_end(void) {
#ifdef CH8_C3_FLOW
    ch8_acoustic_us=esp_timer_get_time()-stage.started-stage.vocoder;
    ch8_us_vocnet=stage.vocoder;    /* 给 bench 用：Flow 路径的声码器耗时 */
    return stage.count ? -15 : 0;
#else
    ch8_acoustic_us=esp_timer_get_time()-stage.started;
    auto& ctx=*stage.ctx;
    (new(&ctx.tables) Stream::RenderTables)->fill(ctx.v);
    auto& vw=*new(ctx.shared) VocScratch;
    int pos=0;
    for(int i=0;i<stage.chunks;++i) {
        const int count=stage.end[i]-pos;
        ctx.vs.reset();
        if(!vw.run_wide(ctx.v,ctx.vs,stage.bank->f+pos,count,count,ctx.write,ctx.user)
           || ctx.vs.time!=count)return -15;
        pos+=count;
    }
    return 0;
#endif
}
#endif
int ch8_sample_rate(void){return 16000;}
size_t ch8_stream_bytes(void){return PREFIX+sizeof(Stream);}
#ifdef CH8_C3_STAGED
// Direct P8 callers own a complete utterance. The UTF-8 wrapper can
// instead accumulate several P8 chunks before reusing the decoder bank.
int ch8_stream(const void* acoustic,size_t a_bytes,const void* vocoder,size_t v_bytes,
               const void* plan,size_t plan_bytes,void* arena,size_t room,
               Ch8PcmSink emit,void* user) {
    ch8_stage_begin();
    int rc=ch8_stage_plan(acoustic,a_bytes,vocoder,v_bytes,plan,plan_bytes,arena,room,emit,user);
    if(rc<0)return rc;
    return ch8_stage_end() ? -5 : rc;
}
int ch8_stage_plan(const void* acoustic,size_t a_bytes,const void* vocoder,size_t v_bytes,
#else
int ch8_stream(const void* acoustic,size_t a_bytes,const void* vocoder,size_t v_bytes,
#endif
               const void* plan,size_t plan_bytes,void* arena,size_t room,
               Ch8PcmSink emit,void* user) {
    if(!arena || (uintptr_t(arena)&7) || room<ch8_stream_bytes() || !emit)return -3;
    // ch8_say_utf8 places the disposable plan in the arena prefix.
    // Each 168-byte output token starts before its 212-byte input row.
    // The reader has already advanced over this span; no future record
    // is touched. Independent external plans are only read.
    if(plan==arena && plan_bytes>CH8_PLAN_MAX)return -1;
    auto* prefix=static_cast<uint8_t*>(arena);
#ifdef CH8_C3_FLOW
    // Any plan extending past BANK is projected in full before Wide starts.
    // For a shorter plan all unread records stay below this boundary.
    ch8_wide_buf=prefix+BANK;
    stage.bank=new(ch8_wide_buf+C3_FLOW_SCRATCH) FlowBank;
#endif
    auto ctx=new(prefix+PREFIX) Stream;
#if CH8_TRI_LIVE
    ctx->live_acoustic=acoustic;
#endif
    if(!ctx->a.load(acoustic,a_bytes,selected->data,selected->magic) || !ctx->v.load(vocoder,v_bytes))return -4;
    return ctx->run(plan,plan_bytes,prefix,emit,user);
}


