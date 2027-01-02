#pragma once
#include "q8base.h"
#include "voice16.h"
namespace ch8 {
#if defined(CH8_C3_NORM)
#include "relative32.inc"
#endif
#ifndef CH8_MAX_PHONES
#define CH8_MAX_PHONES 256
#endif
constexpr I PHONES=CH8_MAX_PHONES;
// A P8 input row becomes an encoded token after its first projection.
// Copy only the features still referenced by duration and prosody. Keep
// their original Q12 representation, including non-binary P8 inputs.
struct Phone {
    uint8_t id,tone;uint16_t forced;
    H p[104];
    I operator[](int j)const{return I(p[j])*(1<<(Q-12));}
};
struct PhoneFeatures {
    uint8_t id,tone,forced,kind; // 0 Mandarin, 1 English, 2 borrowed P8
    U flags;
    union {H detail[4];const Phone* original;};
    // The UTF-8 frontend emits four variable Q12 fields after the input
    // projection. Other fields used by the clocks/decoder are flags
    // (Mandarin tones use 2, the erhua marker uses 4). Direct P8 callers
    // can supply arbitrary Q12 values; read their immutable rows verbatim.
    void read(const Phone& p,bool en,bool own) {
        id=p.id;tone=p.tone;forced=uint8_t(p.forced);
        kind=own?uint8_t(en):2;flags=0;
        if(!own){original=&p;return;}
        detail[0]=p.p[74];detail[1]=p.p[78];detail[2]=p.p[79];detail[3]=p.p[80];
        for(int j=en?58:72;j<90;++j)flags|=U(p.p[j]!=0)<<(j-58);
    }
    I operator[](int j)const {
        if(kind==2)return (*original)[j];
        if(j==74)return I(detail[0])<<(Q-12);
        if(j>=78&&j<=80)return I(detail[j-77])<<(Q-12);
        const I scale=kind?ONE:(j==84?4*ONE:(j>=72&&j<=76?2*ONE:ONE));
        return (flags&(U(1)<<(j-58)))?scale:0;
    }
    bool initial()const{return id>=4 && id<25;}
    bool fric()const{return id==7 || (id>=14 && id<=20) || (id>=22 && id<=24);}
    bool eng_consonant()const{
        switch(id){case 19:case 26:case 22:case 8:case 23:case 21:case 12:case 17:
            case 10:case 20:case 5:case 11:case 27:case 7:return true;default:return false;}
    }
};
static_assert(sizeof(Phone)==212,"unexpected plan layout");
struct Profile {
    I quiet,speed,pitch,clarity,express,protect,pause,latent,bright,soft,cadence,swing,joy,tint,air;
};
struct English {
    I rate,protect,stress,pitch_center,contrast,detail,consonants,curve,level,soft,emphasis,gap,minstart,
      short_scale,short_comma,swing;
    I min_ng;
};
static_assert(sizeof(English)==17*4 && sizeof(Profile)==15*4,"unexpected settings layout");
// LV16U002 stores each weight matrix and its scales only once. The bias
// that immediately follows them in a flat U16 image can live in LV16S2.
inline void speaker_linear(Affine& map,Reader& r,Reader& spk,int n,int o) {
    map.n=n;map.o=o;map.w=r.bytes(n*o);map.scale=r.ints(o);map.bias=spk.ints(o);
}
struct Residual {
    Norm norm;Affine up,down;
    int gap;
    void load(Reader& r,Reader& spk,int dim,int width,int g,bool decoder){
        gap=g;norm.load(spk,dim);
        if(decoder)speaker_linear(up,r,spk,dim*3,width);
        else up.load(r,dim*3,width);
        down.load(r,width,dim);
    }
};
struct ModelPart {
    int width,blocks;
    const I *mean,*sd,*prior,*phone_scale,*tone_scale;
    I vuv_gain;
    const B *phone,*tone;
    Affine pos,dur0,dur2,style0,style2,mix,proj,head;
    Norm encnorm,decnorm;
    Residual enc[4],dec[5];
    void load(Reader& r,Reader& spk) {
        constexpr int d=128,nt=80;
        width=d;blocks=5;
        mean=r.ints(39);sd=r.ints(39);prior=r.ints(80);
        phone=r.bytes(nt*d);phone_scale=r.ints(d);
        tone=r.bytes(6*d);tone_scale=r.ints(d);
        speaker_linear(pos,r,spk,104,d);
        constexpr I e[]={1,2,3,1},c[]={1,2,4,2,1};
        for(int j=0;j<4;++j)enc[j].load(r,spk,d,d+16,e[j],false);
        encnorm.load(spk,d);
        speaker_linear(dur0,r,spk,d,64);speaker_linear(dur2,r,spk,64,1);
        speaker_linear(style0,r,spk,d,64);speaker_linear(style2,r,spk,64,3);
        mix.load(r,3,d);
        speaker_linear(proj,r,spk,d+24,144);
        for(int j=0;j<blocks;++j)dec[j].load(r,spk,144,160,c[j],true);
        decnorm.load(spk,144);speaker_linear(head,r,spk,144,39);
        vuv_gain=r.integer();
    }
};
struct AcousticModel {
    const Profile *common,*styles;
    English en;
    ModelPart zh,eng;
    bool bilingual;
    const Profile& profile(int i)const {return i?styles[i-1]:*common;}
    bool load(const void* data,size_t bytes,const uint8_t* speaker,const char* signature) {
        if(bytes!=867820)return false;
        Reader r(data,bytes,"LV16U002"),spk(speaker,12784,signature);
        if(!r.ok || !spk.ok)return false;
        // The three per-voice styles are followed by the 15 calibrated
        // English controls. The shared file retains swing, min_ng and
        // 34 reserved words. Only the 17 active controls need joining.
        common=r.take<Profile>(1);styles=spk.take<Profile>(3);
        const I* controls=spk.ints(15);
        const I* common_en=r.ints(36);
        if(!r.ok || !spk.ok)return false;
        __builtin_memcpy(&en,controls,15*sizeof(I));
        en.swing=common_en[0];en.min_ng=common_en[1];
        zh.load(r,spk);
        if(!r.ok || !spk.done())return false;
        bilingual=true;
        eng=zh; // scalar metadata copied, all encoder/decoder layers point to the same Flash matrices
        eng.prior=r.ints(80);
        eng.phone=r.bytes(45*128);eng.phone_scale=r.ints(128);
        eng.pos.load(r,104,128);
        if(!r.done())return false;
        for(int i=0;i<4;++i) {
            const Profile& p=profile(i);
            if(p.speed<0.5_q || p.speed>2_q || p.pitch<=0)return false;
        }
        return en.rate>0;
    }
};
// Scheduling checks d before writing offsets. 256 * 128 is at most
// 32768 frames, including an end position just past the last frame.
// At most 254 vowels between the two boundary markers. Store the first
// vowel's index and fetch the original Q12 cadence flags from that token.
struct Timeline {
    I ld,d;
    uint16_t start,left,width,begin,end;
    uint8_t count,first;
};
static_assert(PHONES<=256 && PHONES*128<=65535,"frame offset would not fit");
// Encoder rows always have zero zero-point. The acoustic matrices do
// not consume a row sum (the asymmetric vocoder still uses Row<N>).
struct EncoderRow {
    alignas(4) B x[128];
    I scale;
    View view()const{return {x,scale,0,0};}
    void pack(const I* src,int n){
#if defined(CH8_C3_NORM)
        I z,sum;
        pack32(src,n,x,scale,z,sum,false);
#else
        I largest=0;
        for(int i=0;i<n;++i)largest=imax(largest,absq(src[i]));
        scale=imax(1,(largest+63)/127);
        L inv=((L(1)<<34)+scale/2)/scale;
        for(int i=0;i<n;++i)x[i]=B(clip(rsh(src[i]*inv,34),-127,127));
#endif
    }
};
struct Encoded : PhoneFeatures {
    EncoderRow state;
    Timeline time;
    static void* operator new(size_t,void* dst)noexcept{return dst;}
};
static_assert(sizeof(Encoded)==168 && sizeof(Encoded)<=sizeof(Phone) && alignof(Encoded)<=8,
              "Each encoded token must fit one P8 row");
struct TokenTable {
    uint8_t* data;
    Encoded& operator[](int i)const{
        return *reinterpret_cast<Encoded*>(data+sizeof(Encoded)*i);
    }
    Encoded& start(int i,const PhoneFeatures& features){
        auto dst=new(data+sizeof(Encoded)*i) Encoded;
        static_cast<PhoneFeatures&>(*dst)=features;
        return *dst;
    }
};
// Optional observational callbacks. The default deployment build omits them.
#ifdef CH8_TRACE
struct Observer {
    virtual void duration(int n,int dim,const TokenTable& tokens)=0;
    virtual void raw(const I* x)=0;
};
#endif
// These intermediates die before output() can enter the vocoder.
// Stream restores their lifetime before executing another acoustic step.
struct AcousticTemp {
    Row<160> temp;
    I vec[160],tmp[160],frame[39];
    static void* operator new(size_t,void* p)noexcept{return p;}
};
#ifdef CH8_C3_WIDE
#include "wide.inc"
#endif
struct AcousticWork {
    // Decoder layers need two different window widths. A skip input
    // lives g+2 rows, a normalized context lives 2*g+2. For Mandarin
    // gaps 1,2,4,2,1 the sums are 20 and 30; English needs fewer.
#ifdef CH8_C3_TILES
#ifdef CH8_C3_WIDE
    // The bulk rows are in Wide. Keep only the sum of the layer gaps
    // and twice that many normalized rows across successive blocks.
    Row<144> skip[10],norm[20],zero;
#else
    Row<144> skip[30],item[4],norm[41],zero;
#endif
    #include "residual4.inc"
#else
    Row<144> skip[20],item[2],norm[31],zero;
#endif
    AcousticTemp* work;
    TokenTable seq;
    I ids[16];
    // Only channels 0..37 and the auxiliary scalar are needed across
    // frames. No latent expansion is required for 16 kHz.
    I v[16][39],cached[144];
    I stress[32],gain[32];
    int count,total;
    const AcousticModel* model;
    const ModelPart* net;
    const Profile* cfg;
    const English* english;
    bool en;
#ifdef CH8_TRACE
    Observer* observer;
#endif
    template<class R,int Width> void normalize(const Norm& m,const R& x,Row<Width>& res) {
#if defined(CH8_C3_NORM)
        // Symmetric INT8 rows with scale <= ONE cannot exceed the clip
        // range, so compute moments before dequantization. The normalized
        // float-free vector stays available for the style projection.
        if(U(x.scale)<=ONE && m.n<=144 && x.view().z==0){
            norm32<true>(work->vec,m.n,m.gamma,m.scale,m.beta,x.x,x.scale);
            res.pack(work->vec,m.n);
            return;
        }
#endif
        row24<false>(work->vec,x.view(),m.n);
        m.apply(work->vec);
        res.pack(work->vec,m.n);
    }
    // All the context rows have already been normalized when this is called.
    // The skip rows can alias the destination exactly as in the single-row path.
    template<class R> void batch_residual24(const Residual& m,View l0,View c0,View r0,View l1,View c1,View r1,
                          const R& a,const R& b,R& o0,R& o1){
        const int d=m.norm.n,h=m.up.o;
        Row<160> sec;
        batch_linear24<3>(m.up,work->vec,work->tmp,l0,l1,c0,c1,r0,r1);
        batch_silu24(work->vec,h);batch_silu24(work->tmp,h);
        work->temp.pack(work->vec,h);sec.pack(work->tmp,h);
        batch_linear24<1>(m.down,work->vec,work->tmp,work->temp.view(),sec.view());
        batch_add24(work->vec,a.view(),d);batch_add24(work->tmp,b.view(),d);
        o0.pack(work->vec,d);o1.pack(work->tmp,d);
    }

    // Each batch consumes [i-g,i+batch-1+g]. The 16-row ring holds
    // the maximum four-row span (g <= 3). All normalized rows survive
    // until their final use, even when we replace four skip rows at once.
#ifdef CH8_C3_WIDE
    #include "wide_encoder.inc"
#endif
    void encoder_layer(const Residual& m) {
#ifdef CH8_C3_WIDE
        return wide_encoder_layer(m);
#else
        const int g=m.gap,d=m.norm.n;
        int ready=0;
        auto read=[&](int i)->View {
            return (i<0||i>=count?zero:norm[i&15]).view();
        };
        for(int i=0;i<count;i+=2){
#ifdef CH8_C3_TILES
            const int rows=i+4<=count?4:2;
#else
            const int rows=2;
#endif
            const int end=imin(count,i+rows+g);
            while(ready<end){
                normalize(m.norm,seq[ready].state,norm[ready&15]);
                ++ready;
            }
#ifdef CH8_C3_TILES
            if(rows==4){
                View l[4],c[4],r[4],z[4];
                for(int u=0;u<4;++u){
                    l[u]=read(i+u-g);c[u]=read(i+u);r[u]=read(i+u+g);
                }
                affine4<3>(m.up,quad,l,c,r);
                for(int u=0;u<4;++u){
                    batch_silu24(quad[u],m.up.o);
                    qtemp[u].pack(quad[u],m.up.o);
                    z[u]=qtemp[u].view();
                }
                affine4<1>(m.down,quad,z);
                for(int u=0;u<4;++u){
                    auto& row=seq[i+u].state;
                    batch_add24(quad[u],row.view(),d);
                    row.pack(quad[u],d);
                }
                i+=2;
                continue;
            }
#endif
            auto& a=seq[i].state;
            if(i+1<count){
                auto& b=seq[i+1].state;
                batch_residual24(m,read(i-g),read(i),read(i+g),read(i+1-g),read(i+1),read(i+1+g),
                                 a,b,a,b);
            }else{
                m.up.triple(work->vec,read(i-g),read(i),read(i+g));
                silu24(work->vec,m.up.o);
                work->temp.pack(work->vec,m.up.o);
                m.down.apply(work->vec,work->temp.view());
                accum24(work->vec,a.view(),d);
                a.pack(work->vec,d);
            }
        }
#endif
    }
    void evaluate(const Affine& a,const Affine& b,View x,I* out) {
        a.apply(work->tmp,x);
        silu24(work->tmp,a.o);
        work->temp.pack(work->tmp,a.o);b.apply(out,work->temp.view());
    }
#ifdef CH8_C3_TILES
    bool project4(const Phone* input,bool own,int i) {
        const auto& m=*net;
        const int d=m.width;
        View x[4];
        PhoneFeatures feature[4];
        // The output bank can overlap the UTF-8 plan. Consume all four
        // source records before replacing the first record in the group.
        for(int u=0;u<4;++u){
            const auto& p=input[i+u];
            if(!p.id||p.id>=(en?45:80)||p.tone>5||p.forced>128)return false;
            for(int j=0;j<104;++j){
                if((p.p[j]<0 && !(!en && j==4 && (p.id==28||p.id==29) && p.p[j]==-6554))||p.p[j]>16384)return false;
                work->vec[j]=p[j];
            }
            feature[u].read(p,en,own);
            qtemp[u].pack(work->vec,104);
            x[u]=qtemp[u].view();
        }
        affine4<1>(m.pos,quad,x);
        for(int u=0;u<4;++u){
            const auto& a=feature[u];
            for(int k=0;k<d;++k){
                L val=L(m.phone[d*a.id+k])*m.phone_scale[k]+L(m.tone[d*a.tone+k])*m.tone_scale[k];
                quad[u][k]+=rsh(val,WB-Q);
            }
            seq.start(i+u,a).state.pack(quad[u],d);
        }
        return true;
    }
    __attribute__((noinline)) void encode4(int i){
        const auto& m=*net;
        const int d=m.width;
        View x[4];
        I basis[4][128];
        for(int u=0;u<4;++u){
            normalize(m.encnorm,seq[i+u].state,norm[u]);
            for(int k=0;k<d;++k)basis[u][k]=work->vec[k];
            x[u]=norm[u].view();
        }
        affine4<1>(m.dur0,quad,x);
        for(int u=0;u<4;++u){
            silu24(quad[u],m.dur0.o);
            work->temp.pack(quad[u],m.dur0.o);
            m.dur2.apply(&seq[i+u].time.ld,work->temp.view());
        }
        affine4<1>(m.style0,quad,x);
        for(int u=0;u<4;++u){
            silu24(quad[u],m.style0.o);
            work->temp.pack(quad[u],m.style0.o);
            m.style2.apply(work->tmp,work->temp.view());
            work->temp.pack(work->tmp,3);
            m.mix.apply(work->tmp,work->temp.view());
            for(int k=0;k<d;++k)basis[u][k]+=mul(work->tmp[k],0.4_q);
            seq[i+u].state.pack(basis[u],d);
        }
    }
#endif
    bool project(const Phone* input,bool own){
        if(!input||input[0].id!=1||input[count-1].id!=2)return false;
        const auto& m=*net;
        const int d=m.width;
        int i=0;
#ifdef CH8_C3_TILES
        for(;i+4<=count;i+=4)if(!project4(input,own,i))return false;
#endif
        for(;i<count;++i){
            // Read all of this input record before starting the output
            // object. No input pointer is dereferenced after start().
            const auto& p=input[i];
            if(!p.id||p.id>=(en?45:80)||p.tone>5||p.forced>128)return false;
            for(int j=0;j<104;++j)if((p.p[j]<0 && !(!en && j==4 && (p.id==28||p.id==29) && p.p[j]==-6554))||p.p[j]>16384)return false;
            PhoneFeatures features;
            features.read(p,en,own);
            for(int k=0;k<104;++k)work->vec[k]=p[k];
            work->temp.pack(work->vec,104);
            m.pos.apply(work->vec,work->temp.view());
            for(int k=0;k<d;++k){
                L val=L(m.phone[d*p.id+k])*m.phone_scale[k]+L(m.tone[d*p.tone+k])*m.tone_scale[k];
                work->vec[k]+=rsh(val,WB-Q);
            }
            seq.start(i,features).state.pack(work->vec,d);
        }
        return true;
    }
    void encode(){
        const auto& m=*net;
        const int d=m.width;
        zero.clear(144);
        for(const auto& b:m.enc)encoder_layer(b);
        int i=0;
#ifdef CH8_C3_TILES
        for(;i+4<=count;i+=4)encode4(i);
#endif
        for(;i<count;++i){
            auto& token=seq[i];
            normalize(m.encnorm,token.state,norm[0]);
            evaluate(m.dur0,m.dur2,norm[0].view(),&token.time.ld);
            evaluate(m.style0,m.style2,norm[0].view(),work->tmp);
            work->temp.pack(work->tmp,3);m.mix.apply(work->tmp,work->temp.view());
            for(int k=0;k<d;++k)work->vec[k]+=mul(work->tmp[k],0.4_q);
            token.state.pack(work->vec,d);
        }
    }
    void mandarin_clock() {
        const auto& c=*cfg;
        I weight=0.28_q+mul(0.31_q,imin(ONE,c.swing));
        I gap_rate=divq(c.pause,powq(c.speed,0.35_q));
        I prev=0;
        for(int i=0;i<count;++i) {
            const auto& p=seq[i];I id=p.id;
            I ld=seq[i].time.ld;
            I rawdur=expq(clip(ld,-0.85_q,0.85_q)+net->prior[id]);
            if(id>=4){
                I swing=mul(0.23_q,clip(ld,-0.65_q,0.55_q))
                    -mul(0.064_q,expq(-mul(p[79],3.2_q)))-mul(0.024_q,expq(-mul(p[80],3.5_q)));
                rawdur=mul(rawdur,expq(mul(c.swing,swing)));
            }
            I floor=p.fric()?4.45_q:id>=25?(p.tone==5?4.75_q:5.7_q):2.5_q;
            if(p[84])floor=imax(floor,p.initial()?3.8_q:9.8_q);
            I w=imax(rawdur,mul(floor,c.protect));
            if(id>=25){
                bool pair=i>0 && seq[i-1].initial();
                I goal=p[84]?14_q:p.tone==5?9_q:pair?11.4_q:9.7_q;
                w=imax(w,mul(goal,c.protect)-(pair?prev:0));
            }
            prev=w;
            int d=clip(nearest(divq(imin(w,p.initial()?14_q:27_q),c.speed)),2,42);
            if(id==1)d=7;
            if(id==2)d=12;
            if(id==3) {
                I ref=p[89]?13_q:(p[85]||p[86]||p[87])?31_q:21_q;
                d=clip(nearest(mul(gap_rate,mul(weight,clip(rawdur,4_q,39_q))+mul(ONE-weight,ref))),4,52);
            }
            if(i==1 || (i>0 && seq[i-1].id==3)){
                I onset=(id==10||id==6)?6_q:id==11?5_q:(id==36&&i==1)?14_q:0;
                d=imax(d,nearest(divq(onset,c.speed)));
            }
            seq[i].time.d=d;
        }
    }
    static I en_floor(int id) {
        constexpr I floors[]={3_q,3_q,3_q,3_q,3.5_q,5_q,2.85_q,3_q,4.6_q,3.6_q,4_q,4.6_q,4.6_q,
            3_q,3_q,3_q,4_q,4.4_q,3_q,5.3_q,5.8_q,3.2_q,4.8_q,3.5_q,3_q,3_q,4.1_q,4.6_q};
        return id<28?floors[id]:id==43?3.4_q:id==44?4_q:4.8_q;
    }
    void english_clock() {
        const auto& o=*english;
        I speed=divq(cfg->speed,0.955_q),pause=divq(cfg->pause,0.93_q);
        int words=0;
        for(int i=0;i<count;++i)words+=seq[i][64]>0;
        int start=0;
        for(int i=0;i<count;++i){
            const auto& p=seq[i];int id=p.id;
            bool vowel=id>=28;
            I w=expq(clip(seq[i].time.ld,-1.01_q,1.03_q)+net->prior[id]);
            I floor=en_floor(id)+(vowel&&p.tone==1?0.6_q:0);
            if(i>0 && seq[i-1].id<4 && p[64])floor=imax(floor,mul(o.minstart,vowel?6.6_q:5_q));
            if(vowel)w=mul(w,expq(mul(p[58]-mul(0.32_q,p[60]),o.stress)));
            w=imax(w,mul(floor,o.protect));
            if(words<=3 && id>=4)w=mul(w,o.short_scale);
            int d=clip(nearest(divq(w,mul(speed,o.rate))),2,37);
            // Protect the velar nasal in the English /IH NG Z/ coda.
            // Keep the original vowel, never turn an NG into a hard G.
            if(id==16 && i>0 && i+1<count && seq[i-1].id==37 && !p[65] &&
               seq[i+1].id==26 && seq[i+1][65] && o.min_ng>0)
                d=imax(d,imin(d+4,nearest(o.min_ng)));
            if(id==1)d=8;
            if(id==2)d=11;
            if(id==3){
                I ref=p[83]?29_q:15_q,hold=o.gap;
                if(i>0 && i+1<count && p[81] && imin(seq[i-1][78],seq[i+1][78])<=0.251_q)
                    hold=mul(hold,o.short_comma);
                d=clip(nearest(mul(mul(0.52_q,ref)+mul(0.48_q,w),mul(pause,hold))),5,44);
            }
            seq[i].time.d=d;
            if(p[64])start=i;
            if(p[65]){
                int n=i+1-start;
                I target=seq[start][70]?14_q:n==1?5.6_q:n==2?9.6_q:n==3?12.3_q:0;
                int miss=nearest(divq(mul(target,o.protect),speed)),vowel_idx=-1;
                for(int j=start;j<=i;++j){
                    miss-=seq[j].time.d;
                    if(vowel_idx<0 && seq[j].id>=28)vowel_idx=j;
                }
                if(miss>0 && vowel_idx>=0)seq[vowel_idx].time.d+=miss;
            }
        }
    }
    bool schedule() {
        if(en)english_clock();else mandarin_clock();
        total=0;
        for(int i=0;i<count;++i){
            auto& a=seq[i].time;
            if(seq[i].forced)a.d=seq[i].forced;
            if(a.d<1 || a.d>128)return false;
            a.start=total;
            total+=a.d;
            a.left=a.start;a.width=a.d;a.count=0;
        }
        if(en) {
            int start=0;
            for(int i=0;i<count;++i){
                if(seq[i][64] || seq[i].id<4)start=i;
                if(seq[i][65] || seq[i].id<4){
                    for(int k=start;k<=i;++k){
                        seq[k].time.left=seq[start].time.start;
                        seq[k].time.width=seq[i].time.start+seq[i].time.d-seq[k].time.left;
                    }
                }
            }
        } else {
            int start=1,first=-1,vowels=0;
            for(int i=1;i<count;++i){
                if(seq[i].initial() && i+1<count)seq[i].time.width+=seq[i+1].time.d;
                if(seq[i-1].initial()){seq[i].time.left-=seq[i-1].time.d;seq[i].time.width+=seq[i-1].time.d;}
                if(seq[i].id>=25){if(first<0)first=i;++vowels;}
                if(seq[i].id==2 || seq[i].id==3){
                    if(vowels)for(int k=start;k<i;++k) {
                        seq[k].time.begin=seq[start].time.start;seq[k].time.end=seq[i].time.start;
                        seq[k].time.first=uint8_t(first);
                        seq[k].time.count=vowels;
                    }
                    start=i+1;first=-1;vowels=0;
                }
            }
        }
#ifdef CH8_TRACE
        if(observer)observer->duration(count,net->width,seq);
#endif
#ifdef CH8_DBG_DUMP
        {
            I lmin=0x7fffffff,lmax=-0x7fffffff; L lsum=0;
            for(int i=0;i<count;++i){I v=seq[i].time.ld;lmin=imin(lmin,v);lmax=imax(lmax,v);lsum+=v;}
            ch8_dd[18][0]=count; ch8_dd[18][1]=lmin; ch8_dd[18][2]=lmax;
            ch8_dd[18][3]=I(lsum/count); ch8_dd[18][4]=total;
        }
#endif
        return true;
    }
    void relative(int idx,int t,I* f){
        const auto& p=seq[idx];const auto& a=seq[idx].time;
        I st=2*(t-a.start)+1,ed=2*a.d-st;
#if defined(CH8_C3_NORM)
        I u=(st*ONE+a.d)/(2*a.d), sr=2*(t-a.left)+1;
        I r=U(sr)<=4095u ? (sr*ONE+a.width)/(2*a.width) : ratio(sr,2*a.width);
#else
        I u=ratio(st,2*a.d),r=ratio(2*(t-a.left)+1,2*a.width);
#endif
        f[0]=u;f[1]=ONE-u;f[2]=sinpi(2*u);f[3]=cospi(2*u);f[4]=sinpi(u);
#if defined(CH8_C3_NORM)
        f[5]=relative_table32.duration[a.d];
        f[6]=decay32(st);f[7]=decay32(ed);
        f[8]=imin(ONE,(st*ONE+6)/12);f[9]=imin(ONE,(ed*ONE+6)/12);
#else
        f[5]=lnq(ratio(a.d,10));f[6]=expq(-ratio(st,6));f[7]=expq(-ratio(ed,6));
        f[8]=imin(ONE,ratio(st,12));f[9]=imin(ONE,ratio(ed,12));
#endif
        f[10]=r;f[11]=ONE-r;f[12]=sinpi(r);f[13]=sinpi(2*r);f[14]=cospi(2*r);
#if defined(CH8_C3_NORM)
        f[15]=U(a.width)<=128u ? relative_table32.width[en][a.width]
                               : lnq(ratio(a.width,en?20:14));
#else
        f[15]=lnq(ratio(a.width,en?20:14));
#endif
        f[16]=p.id>=(en?28:25)?ONE:0;
        if(en){
            f[17]=p[58];f[18]=p[60];f[19]=p[69];f[20]=mul(2*u-ONE,p[58]);
            f[21]=mul(p[64],ONE-u);f[22]=mul(p[65],u);f[23]=mul(p[73],r);
        }else{
            I rad=2*r-ONE;
            f[17]=mul(p[84],r);
            f[18]=p[72]+mul(p[73],rad)+mul(p[74],sq(rad))-mul(p[75],rad)-p[76]/2;
            for(int k=0;k<5;++k)f[k+19]=mul(p[72+k],rad);
        }
    }
    void chinese_accent(int i,int t,I& semis,I& change)const{
        const auto& a=seq[i].time;const auto& p=seq[i];
        semis=change=0;
        if(!a.count)return;
        const I question=seq[a.first][85],excited=seq[a.first][86];
        I x=ratio(L(t-a.begin)*a.count,a.end-a.begin);
        I n=a.count*ONE;
        I onset=gauss(0.86_q,x-imin(0.92_q,mul(n,0.42_q)));
        I end=gauss(0.97_q,n-x-0.23_q);
        I peak=gauss(0.65_q,x-imax(n-1.4_q,ONE));
        I weak=p.tone==5?ONE:0;
        semis=mul(0.85_q+mul(0.28_q,excited),onset)+mul(0.35_q+mul(0.32_q,excited),peak)
            +mul(0.34_q+mul(0.9_q,question)+mul(0.7_q,excited),end)
            +mul(0.24_q,cospi(x-0.5_q))-mul(0.32_q,weak);
        change=mul(0.085_q,onset)+mul(0.068_q,peak)+mul(0.048_q+mul(0.04_q,excited),end)
            +mul(0.024_q,cospi(x-0.48_q))-mul(0.026_q,weak);
        semis=mul(semis,cfg->joy);change=mul(change,cfg->joy);
    }
    void english_accent(const PhoneFeatures& p,I relative_pos,I& semis,I& change)const{
        const auto& o=*english;const auto& c=*cfg;
        I r=relative_pos;
        I joy=divq(c.joy,1.54_q);
        I stressed=mul(p[58],ONE-p[69]/2);
        I shape=(stressed-0.34_q)/2+mul(mul(p[73],mul(p[79],1.6_q)+mul(0.46_q,p[80])-0.45_q),r)+mul(p[72],0.26_q);
        I g=mul(o.curve,divq(c.express,1.16_q));
        I accent=mul(joy,0.48_q+mul(0.78_q,stressed)+mul(0.55_q,mul(p[80],p[73]))+mul(0.42_q,ONE-p[74]));
        I arc=sinpi(r)-0.6_q;
        I edge=mul(p[72],0.28_q)+mul(mul(p[73],p[79]/2+mul(p[80],0.34_q)-0.2_q),r);
        I shape2=mul(0.48_q+mul(0.52_q,stressed),arc)+mul(0.48_q,stressed-0.35_q)+edge;
        accent+=mul(mul(o.swing,ONE+joy/4),shape2);
        semis=p.id>=4?mul(g,shape)+accent:0;
        change=mul(o.soft,p[69]+mul(0.35_q,p[60]))+mul(joy/8,p[58])+(p.id>=4?o.level:0);
    }
    void standard(int i,int t,I pitch,I clarity,I position) {
        const auto& m=*net;
        auto& x=v[i];const auto& p=seq[ids[i]];
        if(en) {
            work->vec[0]=mul(work->vec[0],mul(divq(cfg->express,1.16_q),english->contrast));
            english_accent(p,position,stress[7+i],gain[7+i]);
        }else{
            I cadence=mul(0.15_q,p[77])+mul(0.24_q,mul(p[78],p[85]))+mul(0.11_q,p[86]);
            work->vec[0]=mul(work->vec[0],cfg->express)+mul(cadence,cfg->cadence);
            chinese_accent(ids[i],t,stress[7+i],gain[7+i]);
        }
        x[0]=mul(work->vec[0],m.sd[0])+m.mean[0]+pitch;
        x[1]=clip(mul(work->vec[1],m.vuv_gain),-7_q,7_q);
        x[2]=mul(work->vec[2],m.sd[2])+m.mean[2];
        for(int j=3;j<38;++j)x[j]=mul(mul(work->vec[j],m.sd[j]),clarity)+m.mean[j];
        x[38]=mul(work->vec[38],m.sd[38])+m.mean[38];
        if(!en){
            I soft=(p.tone==5?mul(0.055_q,cfg->soft):0)+(p.fric()?mul(0.052_q,cfg->bright):0);
            x[2]+=soft;x[38]+=soft;
        }
    }
    static I smooth(const I* x,int i,int radius,int start,int end) {
        L s=0;
        for(int k=-radius;k<=radius;++k)s+=L(radius+1-absq(k))*x[clip(i+k,start,end-1)];
        return divround(s,(radius+1)*(radius+1));
    }
    void shape(int i,int start,int end,I high) {
        I* x=v[i];
        I semi=smooth(stress,7+i,5,start,end);
        I delta=smooth(gain,7+i,en?3:5,start,end);
        if(en && seq[ids[i]].eng_consonant())delta+=english->consonants;
        x[0]+=mul(semi,divq(LN2,12*0.32925287_q));
        x[0]-=mul(imax(0,x[0]-high),en?0.72_q:0.64_q);
        x[2]+=divq(delta,2.44188_q);x[38]+=divq(delta,2.45_q);
    }
    void finish(int i,int t,Frame& dest) {
        const auto& c=*cfg;
        const int idx=ids[i];
        const auto& p=seq[idx];
        I* x=work->frame;
        if(p.id==3 && seq[idx].time.d>=6){
            int a=t-seq[idx].time.start,edge=imin(a+1,seq[idx].time.d-a);
            I w=mul(c.quiet,(ONE-cospi(imin(ONE,ratio(2*edge-1,7))))/2);
            x[1]+=mul(w,imin(-6.3_q-x[1],0));
            x[2]+=mul(w,imin(-1.91_q-x[2],0));
            x[38]+=mul(w,imin(-1.55_q-x[38],0));
            for(int k=3;k<38;++k)x[k]=mul(x[k],ONE-mul(w,0.84_q));
        }
        for(int j=0;j<39;++j)dest.v[j]=H(to10(x[j]));
    }
    // One encoder pass per language span. The ring decoder can restart
    // from the immutable encoded tokens when a long pause needs replay.
    bool select(const AcousticModel& m,int style,bool is_english,int n,uint8_t* storage){
        if(style<0 || style>=4 || (is_english && !m.bilingual) || n<3 || n>PHONES)return false;
        model=&m;net=is_english?&m.eng:&m.zh;cfg=&m.profile(style);english=&m.en;
        en=is_english;count=n;seq.data=storage;
        return true;
    }
    bool prepare(){
        encode();
        return schedule();
    }
    static bool active(const Frame& f){
        return from10(f.v[38])>-0.65_q || f.v[1]>0 || from10(f.v[2])>-0.62_q;
    }
};
} // namespace ch8
