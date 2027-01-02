// Two exact signed dot products per packed accumulator. Scope: read-only
// bundled assets with matching U16 bounds. Otherwise use pair8.
struct P16Info { U key; uint16_t base,fix; };
#include "c3_pair_bounds.inc"
#ifdef ESP_PLATFORM
extern "C" const uint8_t ch8_acoustic[],ch8_vocoder[];
#define p16_a_base ch8_acoustic
#define p16_v_base ch8_vocoder
#else
extern "C" const uint8_t p16_a_base[] asm("acoustic");
extern "C" const uint8_t p16_v_base[] asm("vocoder");
#endif
extern "C" void ch8_dual16_32(I*,I*,const U*,const B*,U,U);
extern "C" void ch8_dual16_24(I*,I*,const U*,const B*,U,U);
extern "C" void ch8_dual16_16(I*,I*,const U*,const B*,U,U);
extern "C" void ch8_raw16_32(I*,I*,const U*,const B*,U,U);
extern "C" void ch8_raw16_24(I*,I*,const U*,const B*,U,U);
extern "C" void ch8_raw16_16(I*,I*,const U*,const B*,U,U);
extern "C" void ch8_pair8_add(I*,I*,const B*,const B*,const B*,int,int);
static void dotpair24(I*,I*,const B*,const B*,const B*,int,int) __attribute__((noinline));

#ifdef CH8_C3_PANEL_CACHE
#include "panel.inc"
#endif
static inline const P16Info* p16_info(const B* w,int k,int n){
#ifdef CH8_C3_PANEL_CACHE
    // Bounds must refer to the model slice we just copied, including the
    // second and third convolution taps inside a three-way panel.
    const U index=U(uintptr_t(w)-uintptr_t(panel_data));
    if(index<panel_size && U(k*n)<=panel_size-index)w=panel_origin+index;
#endif
    U off=U(uintptr_t(w)-uintptr_t(p16_a_base));
    const P16Info* info;
    if(off<p16_a_bytes)info=&p16_a[off>>10];
    else {
        off=U(uintptr_t(w)-uintptr_t(p16_v_base));
        if(off>=p16_v_bytes)return nullptr;
        info=&p16_v[off>>10];
    }
    if(info->key!=((off&1023u)|(U(k)<<10)|(U(n)<<20)))return nullptr;
    return info;
}
#undef p16_a_base
#undef p16_v_base

// Per 16-input group, Cauchy bounds ensure |sum low| < 65536 and
// |sum delta| < 16384. All packing uses modulo-2^32 unsigned arithmetic.
template<int Max> struct P16Plan {
    U pair[Max],metric[(Max/16)*3];
    bool raw;
    template<bool Raw>
#ifdef CH8_C3_MIXED
    __attribute__((section(".iram1.ch8_pairform")))
#endif
    __attribute__((noinline)) void form(const B* x,const B* y,int k){
        constexpr I offset=0;
        for(int i=0;i+16<=k;i+=16){
            U ta=0,td=0;
            U* bounds=metric+(i>>4)*3;
            #pragma GCC unroll 2
            for(int t=0;t<2;++t){
                U sa=0,sd=0;
                #pragma GCC unroll 8
                for(int j=0;j<8;++j){
                    int q=i+t*8+j;
                    I a=x[q]+offset,d=Raw?I(y[q])+offset:I(y[q])-I(x[q]);
                    pair[q]=U(a)+(U(d)<<(Raw?16:17));
                    sa+=U(a*a);sd+=U(d*d);
                }
                if constexpr(Raw){sa*=4;sd*=4;}
                else sd*=16;
                ta+=sa;td+=sd;
                bounds[1+t]=sa>sd?sa:sd;
            }
            bounds[0]=ta>td?ta:td;
        }
    }
    // Estimate only which layout to try. Every accepted group still uses
    // the exact checked norm, regardless of the sampled score.
#if defined(CH8_C3_FLOW) && defined(CH8_C3_RENDER_DRAM)
__attribute__((section(".iram1.ch8_p16prep")))
#endif
    __attribute__((noinline)) void prep(const B* x,const B* y,int k){
        raw=false;
        if(k>Max || k<16)return;
        // Select only how to pack two rows. Bounds are checked separately.
#ifdef CH8_C3_MIXED
        raw=k==104||k==96||k==112||k==128;
#else
        raw=k==36||k==96||k==112||k==128;
#endif
#if defined(CH16_RAW)
        raw=true;
#elif defined(CH16_DELTA)
        raw=false;
#elif defined(CH16_LEGACY)
        if(k==144||k==120){
            U ax=0,ay=0,ad=0;
            for(int j=0;j<k;j+=8){
                int a=x[j],b=y[j];
                ax+=U(a*a);ay+=U(b*b);ad+=U((b-a)*(b-a));
            }
            raw=2*ad>(ax>ay?ax:ay);
        }
#else
#ifdef CH8_C3_MIXED
        if(k==144||k==128||k==96||k==160
#else
        if(k==144||k==120||k==128||k==96
# if defined(CH16_MORE) || defined(CH16_DENSE)
                || k==160 || k==112
# endif
#endif
        ){
            U ax=0,ay=0,ad=0;
# if defined(CH16_DENSE)
            constexpr int step=4;
# else
            constexpr int step=8;
# endif
            for(int j=2;j<k;j+=step){
                int a=x[j],b=y[j];
                ax+=U(a*a);ay+=U(b*b);ad+=U((b-a)*(b-a));
            }
            raw=4*ad>(ax>ay?ax:ay);
        }
#endif
        if(raw)form<true>(x,y,k);else form<false>(x,y,k);
    }
    struct Job {
        int hits;
        U mask,split;
        bool direct;
        bool begin(I* a,I* b,const U* metric,const P16Info* meta,int k,int n,bool raw,I* deferred=nullptr){
            direct=raw;
            if(!meta || k>Max || (n!=32&&n!=24&&n!=16))return false;
            const U* bound=p16_limit+meta->base;
            const int groups=k>>4;
            hits=0;mask=split=0;
            int extras=0;
            for(int g=0;g<groups;++g){
                U ok=metric[3*g]<=bound[3*g];
                if(!ok && metric[3*g+1]<=bound[3*g+1] && metric[3*g+2]<=bound[3*g+2]){
                    ok=1;split|=U(1)<<g;++extras;
                }
                hits+=int(ok);
                mask|=ok<<g;
            }
            if(hits*3<groups)return false;
            const I bias=-((hits+extras)<<(raw?15:16));
            if(deferred)*deferred=bias;
            else init(a,b,n,bias);
            return true;
        }
        static void init(I* a,I* b,int n,I bias){
            #pragma GCC unroll 8
            for(int j=0;j<n;++j){a[j]=bias;b[j]=0;}
        }
        void finish(I* a,I* b,const B* x,const B* y,const B* w,int k,int n,bool fused=false)const{
            const int groups=k>>4;
            if(!fused) {
            if(direct){
                #pragma GCC unroll 4
                for(int j=0;j<n;++j)a[j]=I(U(a[j])-(U(b[j])<<16));
            }else{
                #pragma GCC unroll 4
                for(int j=0;j<n;++j){
                    a[j]=I(U(a[j])-(U(b[j])<<17));
                    b[j]+=a[j];
                }
            }
            }
            if(hits<groups){
                for(int g=0;g<groups;){
                    if((mask>>g)&1){++g;continue;}
                    int start=g;
                    do{
                        ++g;
                    }while(g<groups && !((mask>>g)&1));
                    ch8_pair8_add(a,b,x+16*start,y+16*start,w+16*start*n,(g-start)*16,n);
                }
            }
            if(k&15)ch8_pair8_add(a,b,x+16*groups,y+16*groups,w+16*groups*n,k&15,n);
        }
    };
    void process(I* a,I* b,const B* w,int n,U mask,U split)const{
        if(raw){
            if(n==32)ch8_raw16_32(a,b,pair,w,mask,split);
            else if(n==24)ch8_raw16_24(a,b,pair,w,mask,split);
            else ch8_raw16_16(a,b,pair,w,mask,split);
        }else{
            if(n==32)ch8_dual16_32(a,b,pair,w,mask,split);
            else if(n==24)ch8_dual16_24(a,b,pair,w,mask,split);
            else ch8_dual16_16(a,b,pair,w,mask,split);
        }
    }
    __attribute__((noinline)) void run(I* a,I* b,const B* x,const B* y,const B* w,int k,int n)const{
        Job job;
        if(!job.begin(a,b,metric,p16_info(w,k,n),k,n,raw))return dotpair24(a,b,x,y,w,k,n);
        process(a,b,w,n,job.mask,job.split);
        job.finish(a,b,x,y,w,k,n);
    }
};

extern "C" void ch8_quad16_32(I*,const U*,const U*,const B*,U);
extern "C" void ch8_quad16_24(I*,const U*,const U*,const B*,U);
extern "C" void ch8_quadflex_32(I*,const U*,const U*,const B*,U,int,int);
extern "C" void ch8_quadflex_24(I*,const U*,const U*,const B*,U,int,int);
extern "C" void ch8_quadflex_16(I*,const U*,const U*,const B*,U,int,int);
extern "C" void ch8_quadhalf_32(I*,const U*,const U*,const B*,U,int,int);
extern "C" void ch8_quadhalf_24(I*,const U*,const U*,const B*,U,int,int);
extern "C" void ch8_quadhalf_16(I*,const U*,const U*,const B*,U,int,int);
#ifdef CH8_C3_MIXED
extern "C" void ch8_quad_mixed(I*,const U*,const U*,const B*,U,U,U,int);
#endif
template<int Max> struct QuadPlan {
    P16Plan<Max> p[2];
#ifdef CH8_C3_STAGED
    // Only the last tile can have fewer than four real rows. For one or
    // two rows, avoid calculating the unused second pair.
    inline void run_rows(I* out,const View* rows,const B* w,int k,int n,int count)const{
#ifdef CH8_C3_FLOW
        return run_rows_view(p,out,rows,w,k,n,count);
    }
    // The streaming convolution reuses packed row pairs across its taps.
    static inline void run_rows_view(const P16Plan<Max>* p,I* out,const View* rows,
                                     const B* w,int k,int n,int count){
        if(count>=3)return run_view(p,out,rows,w,k,n);
#else
        if(count>=3)return run(out,rows,w,k,n);
#endif
        if(count==2)return p[0].run(out,out+PANEL,rows[0].x,rows[1].x,w,k,n);
        dotpanel(out,rows[0].x,w,k,n);
    }
#endif
    void prep(const View* rows,int k){
        p[0].prep(rows[0].x,rows[1].x,k);
        p[1].prep(rows[2].x,rows[3].x,k);
    }
#ifdef CH8_C3_FLOW
    inline void run(I* out,const View* rows,const B* w,int k,int n)const{
        run_view(p,out,rows,w,k,n);
    }
#endif
#ifdef CH8_C3_MIXED
    __attribute__((section(".iram1.ch8_quad")))
#endif
#ifdef CH8_C3_FLOW
    static __attribute__((noinline)) void run_view(const P16Plan<Max>* p,I* out,
                                                  const View* rows,const B* w,int k,int n){
#else
    __attribute__((noinline)) void run(I* out,const View* rows,const B* w,int k,int n)const{
#endif
        typename P16Plan<Max>::Job j[2]{};
        const auto* meta=p16_info(w,k,n);
        bool fused=false;
#ifdef CH8_C3_MIXED
        I bias0=0,bias1=0;
        bool use0=j[0].begin(out,out+PANEL,p[0].metric,meta,k,n,p[0].raw,&bias0);
        bool use1=j[1].begin(out+2*PANEL,out+3*PANEL,p[1].metric,meta,k,n,p[1].raw,&bias1);
        U shared=use0&&use1?(j[0].mask&j[1].mask):0;
        U q0=0,q1=0;
        if(use0&&use1 && shared!=((1u<<(k>>4))-1u)){
            const U* narrow=p16_q+meta->fix;
            for(int g=0;g<(k>>4);++g){
                U bit=1u<<g;
                if(shared&bit)continue;
                const bool bad0=!(j[0].mask&bit), bad1=!(j[1].mask&bit);
                if(bad0&&(p[0].metric[3*g+1]>narrow[2*g]||p[0].metric[3*g+2]>narrow[2*g+1]))continue;
                if(bad1&&(p[1].metric[3*g+1]>narrow[2*g]||p[1].metric[3*g+2]>narrow[2*g+1]))continue;
                if(bad0){
                    ++j[0].hits;j[0].mask|=bit;j[0].split|=bit;q0|=bit;
                    bias0-=4<<(p[0].raw?15:16);
                }
                if(bad1){
                    ++j[1].hits;j[1].mask|=bit;j[1].split|=bit;q1|=bit;
                    bias1-=4<<(p[1].raw?15:16);
                }
                shared|=bit;
            }
        }
        fused=(shared>1)&&shared>2*(q0|q1)&&((shared&~(j[0].split|j[1].split))&1u)&&j[0].mask==j[1].mask;
        if(fused){
            out[0]=bias0;
            out[2*PANEL]=bias1;
        }else{
            if(use0)j[0].init(out,out+PANEL,n,bias0);
            if(use1)j[1].init(out+2*PANEL,out+3*PANEL,n,bias1);
        }
        if(shared)ch8_quad_mixed(out,p[0].pair,p[1].pair,w,shared|(U(fused)<<31),
            (q0<<20)|(j[0].split<<8)|(17u-U(p[0].raw)),(q1<<20)|(j[1].split<<8)|(17u-U(p[1].raw)),n*4);
#else
        bool use0=j[0].begin(out,out+PANEL,p[0].metric,meta,k,n,p[0].raw);
        bool use1=j[1].begin(out+2*PANEL,out+3*PANEL,p[1].metric,meta,k,n,p[1].raw);
        U shared=use0&&use1?(j[0].mask&j[1].mask&~(j[0].split|j[1].split)):0;
        if(shared){
            if(n==16 || p[0].raw || p[1].raw){
                auto kernel=n==32?ch8_quadflex_32:n==24?ch8_quadflex_24:ch8_quadflex_16;
                kernel(out,p[0].pair,p[1].pair,w,shared,17-int(p[0].raw),17-int(p[1].raw));
            }else if(n==32)ch8_quad16_32(out,p[0].pair,p[1].pair,w,shared);
            else ch8_quad16_24(out,p[0].pair,p[1].pair,w,shared);
        }
        if(use0 && use1){
            U split=j[0].split & j[1].split;
            if(split){
                auto kernel=n==32?ch8_quadhalf_32:n==24?ch8_quadhalf_24:ch8_quadhalf_16;
                kernel(out,p[0].pair,p[1].pair,w,split,17-int(p[0].raw),17-int(p[1].raw));
                shared|=split;
            }
        }
#endif
        for(int c=0;c<2;++c){
            I* a=out+(c*2)*PANEL;I* b=a+PANEL;
            const B *x=rows[c*2].x,*y=rows[c*2+1].x;
            if(c?use1:use0){
                U own=j[c].mask&~shared;
                if(own)p[c].process(a,b,w,n,own,j[c].split);
                j[c].finish(a,b,x,y,w,k,n,fused);
            }else dotpair24(a,b,x,y,w,k,n);
        }
    }
};
