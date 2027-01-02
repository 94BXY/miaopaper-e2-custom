// Included inside VocScratch. The first four spectral rows use the
// rendering scratch. Other rows stay in WideOut until their render turn.
static constexpr int WIDE_ROWS=32, SPECTRAL_ROWS=16;
struct WideCore {
    I hidden[WIDE_ROWS][96],buf[WIDE_ROWS][128],in[(WIDE_ROWS+2)*40];
    Row<128> packed[WIDE_ROWS];
    QuadPlan<160> plan[WIDE_ROWS/4];
    static void* operator new(size_t,void* p)noexcept{return p;}
};
struct WideOut {
    I corr[SPECTRAL_ROWS-4][384],env[SPECTRAL_ROWS-4][514];
    QuadPlan<160> plan[SPECTRAL_ROWS/4];
    static void* operator new(size_t,void* p)noexcept{return p;}
};
struct Wide {
    Row<96> head[WIDE_ROWS];
    Row<36> basis[WIDE_ROWS];
    I hz[WIDE_ROWS+1],voiced[WIDE_ROWS];
    View src[WIDE_ROWS];
    I* dst[WIDE_ROWS];
    // Only the encoder needs all eight projection quads. The two spectral
    // projections use at most four, after the encoder has released core.
    static_assert(WIDE_ROWS%4==0 && SPECTRAL_ROWS%4==0);
    union {WideCore core; WideOut out;};
    static void* operator new(size_t,void* p)noexcept{return p;}

    // Complete four timesteps together. Each column uses the same scale and
    // bias. Keep both independent rounding operations of finish_single().
    // At k<=160, |dot|<=160*128^2. With the small scale limits below,
    // |high| <= 1342177280 (<=1207959552 at k<=36). For |bias|<=2^28,
    // adding the packed 2*bias+1 before the last shift still fits int32.
    template<int Extra>
    static inline I finish1(I dot,U sx,U sw,I twice_bias_plus_one){
        /* 原为 RV32 的 mulhsu，S3 上用 q8base.h 的逐位等价实现。 */
        const I half=mulhsu32(I(U(dot)<<9),sx);
        // Rounding before the shift is equivalent to clearing the low bit.
        U t=((U(half)+1)&~1u)<<(Extra-1);
        const I high=mulhsu32(I(t),sw);
        return (twice_bias_plus_one+high)>>1;
    }
    template<int Extra>
    static CH8_HOT(vfinish)
    void finish4(I* const* d,const View* src,const I* tmp,const U* sw,const I* b0,int j){
        I *a=d[0]+j,*b=d[1]+j,*c=d[2]+j,*e=d[3]+j;
        U s0=U(src[0].scale)<<16,s1=U(src[1].scale)<<16;
        U s2=U(src[2].scale)<<16,s3=U(src[3].scale)<<16;
        #pragma GCC unroll 1
        for(int t=0;t<PANEL;++t){
            U w=sw[t];
            I bias=b0[t];
            a[t]=finish1<Extra>(tmp[t],s0,w,bias);
            b[t]=finish1<Extra>(tmp[t+PANEL],s1,w,bias);
            c[t]=finish1<Extra>(tmp[t+2*PANEL],s2,w,bias);
            e[t]=finish1<Extra>(tmp[t+3*PANEL],s3,w,bias);
        }
    }

    __attribute__((noinline)) void finish_tail(const Affine& map,int i,int count,int j,int k,int n,const I* tmp,bool small){
        for(int r=0;r<4&&i+r<count;r++){
            auto* d=dst[i+r]+j;
            const I* a=tmp+r*PANEL;
            const I s=src[i+r].scale;
            if(!small)batch_finish24<1>(d,n,map.bias+j,map.scale+j,a,nullptr,nullptr,s,0,0);
            else if(k<=36)finish_single<3>(d,n,map.bias+j,map.scale+j,a,s);
            else finish_single<1>(d,n,map.bias+j,map.scale+j,a,s);
        }
    }

    // Keep time quads independent. Changing only the order of panels
    // reuses every weight across all quads, with ordinary P16 bounds.
    CH8_HOT(vproj) void project(const Affine& map,int count,QuadPlan<160>* plan){
        if(count==1){map.apply(dst[0],src[0]);return;}
        const int k=map.n;
        ch8_preload(map.w,k*imin(PANEL,map.o));
        U maxrow=0;
        for(int i=0;i<count;++i)maxrow|=U(src[i].scale);
        for(int i=count;i%4;i++)src[i]=src[count-1];
        for(int i=0;i<count;i+=4)plan[i/4].prep(src+i,k);
        I tmp[4*PANEL];
        for(int j=0;j<map.o;j+=PANEL){
            const int n=imin(PANEL,map.o-j);
            const B* w=map.w+j*k;
#ifdef CH8_C3_PANEL_CACHE
            w=ch8::cache_panel(w,k*n);
            if(j+n<map.o)ch8_preload(map.w+(j+n)*k,k*imin(PANEL,map.o-j-n));
#endif
            // Read per-channel scales and biases from Flash once per panel.
            U maxw=0,bias_range=0,sw[PANEL];
            I b0[PANEL];
            for(int t=0;t<n;++t){
                const U scale=U(map.scale[j+t]),bias=U(map.bias[j+t]);
                maxw|=scale;bias_range|=bias+(1u<<28);
                sw[t]=scale<<(k<=36?12:14);b0[t]=I((bias<<1)+1);
            }
            const bool small=maxrow<65536u && k<=160 && maxw<(k<=36?1u<<20:1u<<18);
            for(int i=0;i<count;i+=4){
                plan[i/4].run_rows(tmp,src+i,w,k,n,count-i);
                if(small && bias_range<(1u<<29) && i+4<=count && n==PANEL){
                    if(k<=36)finish4<3>(dst+i,src+i,tmp,sw,b0,j);
                    else finish4<1>(dst+i,src+i,tmp,sw,b0,j);
                    continue;
                }
                finish_tail(map,i,count,j,k,n,tmp,small);
            }
        }
    }
    __attribute__((noinline)) void encode(const VocModel& m,const Frame* frames,
                                           int start,int total,int count){
        auto& a=*new(&core) WideCore;
        for(int i=0;i<count+2;i++){
            const int t=start+i-1;
            I *row=a.in+i*40;
            if(t<0||t>=total){for(int c=0;c<40;c++)row[c]=0;}
            else input(m,frames[t],row);
            if(i>0)hz[i-1]=pitch(frames[imin(total-1,t)]);
            if(i>0 && i<=count){
                voiced[i-1]=(row[1]+ONE)/2;
                basis[i-1].pack(row+2,36);
            }
            // Overlapping three-frame windows share the same clipped values.
            // Keep the basis input unclipped, then clip the stem data once.
            #pragma GCC unroll 4
            for(int c=0;c<40;c++)row[c]=clip(row[c],-5_q,5_q);
        }
        for(int i=0;i<count;i++){
            a.packed[i].pack(a.in+40*i,120);
            src[i]=a.packed[i].view();dst[i]=a.hidden[i];
        }
        project(m.stem,count,a.plan);
        for(const auto& b:m.block){
            for(int i=0;i<count;i++){
                for(int j=0;j<96;j++)a.buf[i][j]=a.hidden[i][j];
                b.norm.apply(a.buf[i]);
                a.packed[i].pack(a.buf[i],96);
                src[i]=a.packed[i].view();dst[i]=a.buf[i];
            }
            project(b.up,count,a.plan);
            for(int i=0;i<count;i++){
                silu24(a.buf[i],128);a.packed[i].pack(a.buf[i],128);
                src[i]=a.packed[i].view();
            }
            project(b.down,count,a.plan);
            for(int i=0;i<count;i++)for(int j=0;j<96;j++)a.hidden[i][j]+=a.buf[i][j];
        }
        for(int i=0;i<count;i++){
            m.norm.apply(a.hidden[i]);head[i].pack(a.hidden[i],96);
        }
    }
};
static_assert(sizeof(Wide)<=60*1024 && alignof(Wide)<=16,"C3 wide vocoder arena");
#ifdef CH8_C3_FLOW
// [previous or placeholder, n output frames, optional lookahead].
// At the left edge encode() sees t=-1 and fills its input with zero.
// At the right edge it pads the last input with zero and holds F0.
// Only the local array index restarts; phase, RNG and overlap persist.
bool run_flow(const VocModel& m,VocState& s,const Frame* frames,int n,bool last,
              int (*write)(void*,const H*,int),void* user){
    if(!frames || n<1 || n>WIDE_ROWS)return false;
    const int left=s.time!=0;
    return run_wide(m,s,frames+(1-left),left+n+int(!last),n,write,user,left);
}
#endif
bool run_wide(const VocModel& m,VocState& s,const Frame* frames,int total,int n,
              int (*write)(void*,const H*,int),void* user
#ifdef CH8_C3_FLOW
              ,int start=-1
#endif
              ){
#ifdef CH8_C3_FLOW
    if(start<0)start=s.time;
    if(!frames || !write || s.time<0 || start>total || n<0 || n>total-start)return false;
#else
    if(!frames || !write || s.time<0 || s.time>total || n<0 || n>total-s.time)return false;
#endif
    // No transform is live during the neural projections. Rendering
    // overwrites the FFT scratch only after both projections finish.
    static_assert(sizeof(fft)>=128*PANEL);
    bind_panel(fft,sizeof(fft));
#ifdef CH8_C3_FLOW
    // This prefix is released by the acoustic decoder between blocks.
    // The frame queue must remain outside it while callbacks are active.
    static_assert(sizeof(Wide)<=CH8_WIDE_BYTES,"shared acoustic prefix too small");
    auto& w=*new(ch8_wide_buf) Wide;
#else
    auto& w=*new(ch8_voc_buf) Wide;
#endif
    while(n>0){
        const int count=imin(n,WIDE_ROWS);
#ifdef CH8_C3_FLOW
        w.encode(m,frames,start,total,count);
        start+=count;
#else
        w.encode(m,frames,s.time,total,count);
#endif
        auto& out=*new(&w.out) WideOut;
        for(int at=0;at<count;at+=SPECTRAL_ROWS){
            const int span=imin(SPECTRAL_ROWS,count-at);
            for(int i=0;i<span;i++){
                w.src[i]=w.basis[at+i].view();
                w.dst[i]=i<4?env[i]:out.env[i-4];
            }
            w.project(m.basis,span,out.plan);
            for(int i=0;i<span;i++){
                w.src[i]=w.head[at+i].view();
                w.dst[i]=i<4?corr[i]:out.corr[i-4];
            }
            w.project(m.head,span,out.plan);
            for(int i=0;i<span;i++){
                const int r=i%4;
                hz[r]=w.hz[at+i];hz[r+1]=w.hz[at+i+1];
                voiced[r]=w.voiced[at+i];
                const I* correction=i<4?corr[i]:out.corr[i-4];
                I* envelope=i<4?env[i]:out.env[i-4];
                if(write(user,render(m,s,r,correction,envelope),HOP16))return false;
            }
        }
        n-=count;
    }
    return true;
}
