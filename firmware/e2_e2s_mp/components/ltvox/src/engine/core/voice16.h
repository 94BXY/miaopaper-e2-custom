#pragma once
#include "q8base.h"
namespace ch8 {
#include "native_fft.inc"
#ifdef CH8_DBG_VOC
/* 测试台专用探针输出（喵喵机固件不定义 CH8_DBG_VOC）。 */
extern "C" int32_t ch8_dv[16];
extern "C" int32_t ch8_dv2[16];
extern "C" int32_t ch8_dv3[16];
extern "C" int32_t ch8_dv4[16];
extern "C" int32_t ch8_dv5[16];
#endif

constexpr int FRAME_RING=8, HOP16=200;
struct FilterBlock {
    Norm norm;
    Affine up,down;
    void load(Reader& r){norm.load(r,96);up.load(r,96,128);down.load(r,128,96);}
};
struct VocModel {
    const I *mu,*inv,*damp,*win,*pulse;
    Affine stem,head,basis;
    FilterBlock block[2];
    Norm norm;
    I noise;
    bool load(const void* data,size_t bytes){
        Reader r(data,bytes,"N16V32V1");
        mu=r.ints(3);inv=r.ints(3);
        stem.load(r,120,96);
        for(auto& b:block)b.load(r);
        norm.load(r,96);
        head.load(r,96,384);basis.load(r,36,514);
        damp=r.ints(257);win=r.ints(400);pulse=r.ints(1025);noise=r.integer();
        return r.done();
    }
};
struct VocState {
    U phase,rng;
    int time;
    I exc[HOP16],tail[HOP16];
    void reset(){
        phase=0;rng=0x96ef4e35u;time=0;
        for(I& v:tail)v=0;
    }
    // Four independent approximately uniform bytes per normal variate.
    // The sum has std ~147.8, target spectral std is ten in Q19.
    I random(){
        U x=rng;
        x^=x<<13;x^=x>>17;x^=x<<5;rng=x;
        U t=(x&0x00ff00ffu)+((x>>8)&0x00ff00ffu);
        return (I((t+(t>>16))&65535)-510)*35473;
    }
};
struct alignas(8) VocScratch {
    static void* operator new(size_t,void* p)noexcept{return p;}
    // Maximum four output frames. One frame ahead and one back.
#ifdef CH8_VOC_WIDE
    I hz[5],voiced[4],corr[4][384],env[4][514];
#else
    I hz[5],voiced[4],in[6][40];
    I hidden[4][96],buf[4][128],corr[4][384],env[4][514];
    Row<128> row[4];
#ifdef CH8_C3_FLOW
    /* 非 wide 声码器也按 32 帧一批收帧（flow_batch.inc 的批大小），
     * 内部再按已验证的 4 帧一组调用 network()/render()。 */
    static constexpr int WIDE_ROWS=32;
#endif
#endif
    I wave[514];
    Cplx fft[512];
    H pcm[200];
    static I pitch(const Frame& f){
        return expq(clip(mul(from10(f.v[0]),0.32925287_q)+4.95309067_q,3.85_q,6.2_q));
    }
    static void input(const VocModel& m,const Frame& f,I* x){
        x[0]=mul(from10(f.v[0])-m.mu[0],m.inv[0]);
        x[1]=2*sigmoid(from10(f.v[1]))-ONE;
        x[2]=mul(from10(f.v[2])-m.mu[1],m.inv[1]);
        for(int k=3;k<38;++k)x[k]=from10(f.v[k]);
        x[38]=mul(from10(f.v[38])-m.mu[2],m.inv[2]);x[39]=0;
    }
#ifndef CH8_VOC_WIDE
    template<size_t Dst> static void project(const Affine& map,I (&y)[4][Dst],const View* a,int n){
#ifdef CH8_DBG_SEQ
        for(int i=0;i<n;++i)map.apply(y[i],a[i]);
#else
        if(n==1)map.apply(y[0],a[0]);
        else affine4<1>(map,y,a);
#endif
    }
    void network(const VocModel& m,const VocState& s,const Frame* ring,int total,int n){
        View a[4];
        for(int i=0;i<n+2;++i){
            const int t=s.time+i-1;
            if(t<0||t>=total){for(I& x:in[i])x=0;}
            else input(m,ring[t&(FRAME_RING-1)],in[i]);
            if(i>0)hz[i-1]=pitch(ring[imin(total-1,t)&(FRAME_RING-1)]);
        }
        for(int i=0;i<n;i++){
            voiced[i]=(in[i+1][1]+ONE)/2;
            row[i].pack(in[i+1]+2,36);
        }
#ifdef CH8_DBG_DUMP
        if(s.time==40){
            for(int i=0;i<6;++i)
                for(int j=0;j<40;++j)ch8_dd[19+i][j]=in[i][j];
            ch8_dd[23][1]=n;
        }
#endif
        for(int i=0;i<(n==1?1:4);i++)a[i]=row[imin(i,n-1)].view();
        project(m.basis,env,a,n);
        for(int i=0;i<n;i++){
            for(int k=0;k<3;++k)for(int j=0;j<40;++j)buf[i][40*k+j]=clip(in[i+k][j],-5_q,5_q);
            row[i].pack(buf[i],120);
        }
        for(int i=0;i<(n==1?1:4);i++)a[i]=row[imin(i,n-1)].view();
        project(m.stem,hidden,a,n);
#ifdef CH8_DBG_DUMP
        if(s.time==40)for(int j=0;j<96;++j)ch8_dd[27][j]=hidden[0][j];
#endif
        {   int bi=0;
        for(const auto& b:m.block){
            for(int i=0;i<(n==1?1:4);i++){
                for(int j=0;j<96;++j)buf[i][j]=hidden[i][j];
                b.norm.apply(buf[i]);row[i].pack(buf[i],96);a[i]=row[i].view();
            }
            project(b.up,buf,a,n);
            for(int i=0;i<(n==1?1:4);i++){
                silu24(buf[i],128);row[i].pack(buf[i],128);a[i]=row[i].view();
            }
            project(b.down,buf,a,n);
            for(int i=0;i<(n==1?1:4);i++)for(int j=0;j<96;j++)hidden[i][j]+=buf[i][j];
#ifdef CH8_DBG_DUMP
            if(s.time==40){
                if(bi==0)for(int j=0;j<96;++j)ch8_dd[27][100+j]=hidden[0][j];
                else for(int j=0;j<96;++j)ch8_dd[28][j]=hidden[0][j];
            }
#endif
            ++bi;
        } }
        for(int i=0;i<(n==1?1:4);i++){
            m.norm.apply(hidden[i]);row[i].pack(hidden[i],96);a[i]=row[i].view();
        }
#ifdef CH8_DBG_DUMP
        if(s.time==40){
            for(int j=0;j<96;++j)ch8_dd[28][100+j]=hidden[0][j];
            for(int j=0;j<96;++j)ch8_dd[29][100+j]=env[0][j];
        }
#endif
        project(m.head,corr,a,n);
#ifdef CH8_DBG_DUMP
        if(s.time==40)for(int j=0;j<96;++j)ch8_dd[29][j]=corr[0][j];
        for(int i=0;i<n;++i){
            const int t=s.time+i;
            if(t<200){
                I cm=0;for(int j=0;j<384;++j)cm=imax(cm,absq(corr[i][j]));
                ch8_dd[30][t]=cm;
                L es=0;for(int j=0;j<257;++j)es+=env[i][j];
                ch8_dd[31][t]=I(es/257);
            }
        }
#endif
    }
#ifdef CH8_C3_FLOW
    /* S3 版 run_flow：与上游 wide 版接口一致，但不把声码器权重摊到 32 帧
     * （那要 49 KB 暂存区），而是按老的 4 帧一组 network()+render() 跑。
     * 帧序与上游一致：frames[0] 是上一帧占位（首帧未用），
     * frames[1..n] 是 n 个输出帧，!last 时 frames[n+1] 是下一帧前瞻。
     * 数值与 v25 的 tick() 路径逐位相同（同一套 network/render 代码）。 */
    bool run_flow(const VocModel& m,VocState& s,const Frame* frames,int n,bool last,
                  int (*write)(void*,const H*,int),void* user){
        if(!frames || !write || n<1 || n>WIDE_ROWS)return false;
        const int left=s.time!=0;
        const Frame* f=frames+(1-left);
        const int base=s.time-left;
        const int total=base+left+n+int(!last);
        Frame ring[FRAME_RING];
        int done=0;
        while(done<n){
            const int chunk=imin(4,n-done);
            const int t0=s.time;
            for(int i=-1;i<=chunk;++i){
                const int t=t0+i;
                if(t>=0 && t<total)ring[t&(FRAME_RING-1)]=f[t-base];
                else { Frame z={}; ring[t&(FRAME_RING-1)]=z; }
            }
            network(m,s,ring,total,chunk);
            for(int i=0;i<chunk;++i){
                const H* pcm=render(m,s,i);
                if(write(user,pcm,HOP16))return false;
            }
            done+=chunk;
        }
        return true;
    }
#endif
#endif
    static U increment(I f){return U((L(f)*8192+8000)/16000);}
    static I amplitude(I f){return I(isqrt(W(ratio(L(16000)*ONE,f))*ONE));}
    void excite(const VocModel& m,VocState& s,I start,I end){
        I step=I(increment(start)),amp=amplitude(start);
        I ds=(I(increment(end))-step)/HOP16,da=(amplitude(end)-amp)/HOP16;
        U phase=s.phase;
        for(int j=0;j<HOP16;j++){
            step+=ds;amp+=da;phase+=U(step);
            U d=phase>0x80000000u?0u-phase:phase;
            I value=0;
            if(d<U(step)*8u){
                U b=U((W(d)<<17)/U(step));
                I i=I(b>>10),x=m.pulse[i],y=m.pulse[i+1];
                value=mul(x+rsh(L(y-x)*(b&1023),10),amp);
            }
            s.exc[j]=value;
        }
        s.phase=phase;
    }
    static I band(const I* a,int j){
        I v=a[imin(j>>1,127)];
        if(!(j&1)||j>=255)return v;
        return (v+a[(j>>1)+1]+1)>>1;
    }
#ifdef CH8_VOC_WIDE
    #include "voice_wide.inc"
#endif
#ifdef CH8_C3_RENDER
    #include "render32.inc"
#else
    const H* render(const VocModel& m,VocState& s,int i){
#ifdef CH8_DBG_VOC
        if(!s.time && !ch8_dv2[15]){
            /* 只看第一帧：把模型标量表（damp/win/pulse/mu/inv）的实际范围导出来。 */
            I dmin=m.damp[0],dmax=m.damp[0];L dsum=0;
            for(int j=0;j<257;++j){dmin=imin(dmin,m.damp[j]);dmax=imax(dmax,m.damp[j]);dsum+=m.damp[j];}
            ch8_dv2[0]=dmin;ch8_dv2[1]=dmax;ch8_dv2[2]=I(dsum/257);
            I wmin=m.win[0],wmax=m.win[0];
            for(int j=0;j<400;++j){wmin=imin(wmin,m.win[j]);wmax=imax(wmax,m.win[j]);}
            ch8_dv2[3]=wmin;ch8_dv2[4]=wmax;
            I pmin=m.pulse[0],pmax=m.pulse[0];
            for(int j=0;j<1025;++j){pmin=imin(pmin,m.pulse[j]);pmax=imax(pmax,m.pulse[j]);}
            ch8_dv2[5]=pmin;ch8_dv2[6]=pmax;
            ch8_dv2[7]=m.mu[0];ch8_dv2[8]=m.inv[0];
            ch8_dv2[9]=m.mu[1];ch8_dv2[10]=m.inv[1];
            ch8_dv2[11]=m.mu[2];ch8_dv2[12]=m.inv[2];
            ch8_dv2[13]=m.basis.n;ch8_dv2[14]=m.basis.o;
            ch8_dv2[15]=1;
        }
#endif
        if(!s.time)excite(m,s,hz[i],hz[i]);
        for(int j=0;j<200;j++)wave[j]=mul(s.exc[j],m.win[j]);
        excite(m,s,hz[i],hz[i+1]);
        for(int j=0;j<200;j++)wave[j+200]=mul(s.exc[j],m.win[j+200]);
        for(int j=400;j<512;j++)wave[j]=0;
#ifdef CH8_DBG_VOC
        /* 测试台探针（只在 CH8_DBG_VOC 下编译，喵喵机固件没有这段）。 */
        {
            I em = 0;
            for (int j = 0; j < 512; ++j) em = imax(em, absq(wave[j]));
            ch8_dv[0] = imax(ch8_dv[0], em);
        }
#endif
        real32(fft,wave);
#ifdef CH8_DBG_VOC
        {
            I fm = 0;
            for (int j = 0; j < 512; ++j) {
                fm = imax(fm, absq(fft[j].r));
                fm = imax(fm, absq(fft[j].i));
            }
            ch8_dv[1] = imax(ch8_dv[1], fm);
            ch8_dv[2] = imax(ch8_dv[2], voiced[i]);
            ch8_dv[3] = imin(ch8_dv[3], hz[i]);
            ch8_dv[4] = imax(ch8_dv[4], hz[i+1]);
            ch8_dv[5] = m.noise;
        }
#endif
        const I* c=corr[i];const I* e=env[i];
#ifdef CH8_DBG_VOC
        if(s.time==40){   /* 第 40 帧：连续 16 个 bin 的 env / corr / bias */
            for(int j=0;j<16;++j){ch8_dv3[j]=e[j];ch8_dv5[j]=c[j];ch8_dv4[j]=m.basis.bias[j];}
        }
#endif
#ifdef CH8_DBG_DUMP
        if(s.time==40)ch8_dd[23][0]=i;
#endif
        const I v=voiced[i];
        U bound=0;
#ifdef CH8_DBG_VOC
        {
            I emin = e[0], emax = e[0];
            L esum = 0;
            for (int j = 0; j < 257; ++j) {
                emin = imin(emin, e[j]);
                emax = imax(emax, e[j]);
                esum += e[j];
            }
            ch8_dv[6] = imin(ch8_dv[6], emin);
            ch8_dv[7] = imax(ch8_dv[7], emax);
            ch8_dv[8] = I(esum / 257);   /* 末帧 env 均值 */
            I cmin = c[0], cmax = c[0];
            for (int j = 0; j < 384; ++j) {
                cmin = imin(cmin, c[j]);
                cmax = imax(cmax, c[j]);
            }
            ch8_dv[9] = imin(ch8_dv[9], cmin);
            ch8_dv[10] = imax(ch8_dv[10], cmax);
        }
        I dvh = 0, dva = 0, dvn = 0;
#endif
        for(int j=0;j<257;j++){
            I h=mul(expq(clip(e[j]+band(c,j),-12.8_q,1.4_q)),v);
            I g=mul(expq(clip(e[j]+band(c+128,j),-12.8_q,1.4_q)),ONE-mul(v,ONE-m.damp[j]));
            g=mul(g,m.noise);
#ifdef CH8_DBG_NONOISE
            g=0;   /* 探针：只看谐波，关掉噪声支路 */
#endif
            I ph=e[257+j]+band(c+256,j);
            U angle=U((L(ph)*683565276)>>19);
            I re=rsh(L(h)*cos30(angle),30),im=rsh(L(h)*sin30(angle),30);
            Cplx a=product(fft[j],{re,im});
            I nr=s.random(),ni=s.random();
            I b=add_mix(a.r,mul_safe(nr,g)),d=add_mix(a.i,mul_safe(ni,g));
            if(j==0||j==256)d=0;
#ifdef CH8_DBG_VOC
            if(s.time==40 && (j&15)==0){
                ch8_dv4[j>>4]=imax(absq(fft[j].r),absq(fft[j].i));
                ch8_dv5[j>>4]=h;
            }
            dvh = imax(dvh, h);
            dva = imax(dva, imax(absq(a.r), absq(a.i)));
            dvn = imax(dvn, absq(mul_safe(ni, g)));
#endif
            wave[j]=b;wave[j+257]=d;
            bound|=(U(b)+(1u<<27))|(U(d)+(1u<<27));
        }
#ifdef CH8_DBG_VOC
        ch8_dv[11] = imax(ch8_dv[11], dvh);   /* 谐波幅度 max */
        ch8_dv[12] = imax(ch8_dv[12], dva);   /* 激励频谱×谐波 max */
        ch8_dv[13] = imax(ch8_dv[13], dvn);   /* 噪声项 max */
#endif
        inverse32(fft,wave,bound);
        for(int j=0;j<200;j++){
            I y=s.tail[j]+mul(fft[j].r,m.win[j]);
            s.tail[j]=mul(fft[j+200].r,m.win[j+200]);
            pcm[j]=H(clip(rsh(y,Q-15),-32768,32767));
        }
#ifdef CH8_DBG_VOC
        {
            I pm = 0;
            for (int j = 0; j < 200; ++j) pm = imax(pm, absq(pcm[j]));
            ch8_dv[14] = imax(ch8_dv[14], pm);
            ch8_dv[15] = s.time;
        }
#endif
        ++s.time;
        return pcm;
    }
#endif
};
} // namespace ch8
