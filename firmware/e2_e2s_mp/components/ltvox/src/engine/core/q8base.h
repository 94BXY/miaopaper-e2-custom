#pragma once
// Freestanding integer kernels for Chotu. All activations entering neural
// products are signed 8-bit. Bias/nonlinear values use Q19 and scales Q26.
// This header uses no heap, filesystem, C++ library, or floating point.
#include <stdint.h>
#include <stddef.h>
#include "tables.h"
#include "chotu8.h"
#include "esp_timer.h"
extern "C" { extern long long ch8_us_dot; extern int ch8_force_c; }
namespace ch8 {
using I = int32_t;
using L = int64_t;
using U = uint32_t;
using W = uint64_t;
using B = int8_t;
using H = int16_t;
constexpr int Q=19, WB=26, ONE=1<<Q, PI=1647099, LN2=363409;
/* 上游把几个热点函数钉进 .iram1（RISC-V 上没问题）。Xtensa 的 GCC 会把
 * 字面量池（l32r 的目标）放在函数之后，链接期报
 * "dangerous relocation: l32r: literal placed after use"，所以 S3 上不复刻
 * 这个摆放，退回普通段（S3 的收益主要来自 flash 读得少，不在 IRAM 摆放）。 */
#if defined(__riscv)
#define CH8_HOT(name) __attribute__((noinline,section(".iram1.ch8_" #name)))
#else
#define CH8_HOT(name) __attribute__((noinline))
#endif
constexpr I imin(I x,I y) { return x<y?x:y; }
constexpr I imax(I x,I y) { return x>y?x:y; }
constexpr I clip(I x,I lo,I hi) { return imin(hi,imax(x,lo)); }
constexpr I absq(I x) { return x<0?-x:x; }
constexpr I sat(L x) { return x>2147483647?2147483647:x<-2147483647?-2147483647:(I)x; }
constexpr I rsh(L x,int n) { return I((x+(L(1)<<(n-1)))>>n); }
constexpr I divround(L a,L b) { return I((a+(a<0?-(b/2):b/2))/b); }
constexpr I ratio(L a,L b) { return divround(a*ONE,b); }
// Decimal constants are parsed as integer characters at compile time.
template<char... C> constexpr I operator""_q() {
    const char digits[]={C...}; L n=0,d=1; bool frac=false;
    for (char c:digits) { if(c=='.') frac=true; else { n=n*10+c-'0'; if(frac)d*=10; } }
    return ratio(n,d);
}
constexpr I mul(I a,I b) { return rsh(L(a)*b,Q); }
constexpr I divq(I a,I b) { return ratio(a,b); }
constexpr I sq(I a) { return mul(a,a); }
constexpr I to10(I x) {return clip(rsh(x,Q-10),-32768,32767);}
constexpr I from10(H x) {return I(x)*(1<<(Q-10));}
constexpr I nearest(I x) {
    I n=x>>Q,r=x&(ONE-1);
    return n+(r>ONE/2 || (r==ONE/2 && (n&1)));
}
#if defined(CH8_C3_NORM)
#include "sqrt32.inc"
#else
inline U isqrt(W x) {
    if(!x)return 0;
    W a=x; unsigned bits=1;
    for(unsigned s=32;s;s>>=1) if(a>>s){a>>=s;bits+=s;}
    W y=W(1)<<((bits+1)/2);
    for (;;) { W z=(y+x/y)>>1; if(z>=y)return (U)y; y=z; }
}
#endif
constexpr I lnq(I x) {
    if(x<=0)return -16*ONE;
    I k=0;
    while(x<ONE) { x*=2; --k; }
    while(x>=2*ONE) { x>>=1; ++k; }
    I y=divq(x-ONE,x+ONE),y2=sq(y),term=y,t=y;
    for(I i=3;i<=13;i+=2){term=mul(term,y2);t+=divround(term,i);}
    return k*LN2+2*t;
}
constexpr I exp_reference(I x) {
    if(x<=-14*ONE)return 0;
    x=imin(x,8*ONE);
    I k=divround(x,LN2);
    // Use Q30 for reduction and Horner evaluation to preserve F0 phase.
    I r=I(L(x)*2048-L(k)*744261118), z=(1<<30);
    for(int j=8;j>=1;--j) z=(1<<30)+divround(rsh(L(r)*z,30),j);
    return k>=11?I(L(z)*(L(1)<<(k-11))):rsh(z,11-k);
}
#ifdef CH8_C3_MATH
#include "exp32.inc"
#else
inline I expq(I x){return exp_reference(x);}
#endif
inline I gauss(I k,I x) { return absq(x)>5*ONE?0:expq(-mul(k,sq(x))); }
inline I powq(I a,I k) { return a<=0?0:expq(mul(lnq(a),k)); }
#if defined(CH8_C3_NORM)
#include "net32.inc"
#endif
inline I transfer(I x,const I* t,int cap) {
    I a=absq(x),k=a>>(Q-5);
    I y=(k>=cap)?ONE:t[k]+rsh(L(t[k+1]-t[k])*(a&((1<<(Q-5))-1)),Q-5);
    return x<0?ONE-y:y;
}
inline I sigmoid(I x) { return transfer(x,sig_lut,448); }
#if defined(CH8_C3_NORM)
inline I silu(I x) {return activate32(x,sig_lut);}
inline I gelu(I x) {return activate32(x,cdf_lut);}
#else
inline I silu(I x) { return mul(x,sigmoid(x)); }
inline I gelu(I x) { return mul(x,transfer(x,cdf_lut,192)); }
#endif
// Full turn = 2^32. Quarter-wave interpolation yields Q30.
inline I sin30(U x) {
    U u=x&0x3fffffffu;
    if(x&0x40000000u)u=0x40000000u-u;
    U k=u>>20;
    I y=sine_lut[k];
    if(k<1024)y+=rsh(L(sine_lut[k+1]-y)*(u&0xfffff),20);
    return (x&0x80000000u)?-y:y;
}
inline I cos30(U x) { return sin30(x+0x40000000u); }
inline I sinpi(I x) { return rsh(sin30(U(x)<<(31-Q)),30-Q); }
inline I cospi(I x) { return rsh(cos30(U(x)<<(31-Q)),30-Q); }
using Frame=::Ch8Frame;
static_assert(sizeof(Frame)==78,"unexpected frame layout");
struct Reader {
    const uint8_t* ptr; size_t remain; bool ok;
    Reader(const void* buffer,size_t bytes,const char* sig):ptr((const uint8_t*)buffer),
       remain(bytes),ok(buffer && bytes>=8 && (uintptr_t(buffer)&3)==0) {
        if(!ok)return;
        for(int i=0;i<8;++i)if(ptr[i]!=uint8_t(sig[i]))ok=false;
        ptr+=8; remain-=8;
    }
    template<class T> const T* take(size_t n) {
        size_t size=(sizeof(T)*n+3)&~size_t(3);
        if(!ok || size>remain){ok=false;return nullptr;}
        const T* result=reinterpret_cast<const T*>(ptr);
        ptr+=size;remain-=size;
        return result;
    }
    const I* ints(int n){return take<I>(n);}
    I integer(){const I* i=ints(1);return i?*i:0;}
    const B* bytes(int n){return take<B>(n);}
    bool done()const{return ok && !remain;}
};
struct View {
    const B* x; I scale,z,sum;
    I value(int j)const{return (x[j]-z)*scale;}
};
template<int N> struct Row {
    alignas(4) B x[N];
    I scale,z,sum;
    View view()const{return {x,scale,z,sum};}
    I value(int j)const{return (x[j]-z)*scale;}
    // One dynamic scale per timestep and vector. Narrow INT8 at all edges.
    void pack(const I* src,int n,bool asym=false) {
#if defined(CH8_C3_NORM)
        if(N>4){
            pack32(src,n,x,scale,z,sum,asym);
            return;
        }
#endif
        I lo=0,hi=0;
        for(int j=0;j<n;++j){lo=imin(lo,src[j]);hi=imax(hi,src[j]);}
        scale=asym?imax(1,divround(L(hi)-lo,255)):imax(1,(imax(hi,-lo)+63)/127);
        z=asym?clip(divround(-lo,scale)-128,-128,127):0;
        // Use a single reciprocal to avoid a per-channel hardware division.
        L reciprocal=((L(1)<<34)+scale/2)/scale;
        sum=0;
        for(int j=0;j<n;++j) {
            I q=clip(rsh(src[j]*reciprocal,34)+z,asym?-128:-127,127);
            x[j]=B(q);sum+=q-z;
        }
    }
    void clear(int n){for(int i=0;i<n;++i)x[i]=0;scale=z=sum=0;}
};
inline I rescale(L d,I s) {
    // The first right shift leaves 8+ significant bits beyond Q19, while
    // preventing a large intermediate value on asymmetric vocoder layers.
#if defined(CH8_C3_NORM)
    return rescale32(d,s);
#else
    return rsh(((d+128)>>8)*s,WB-8);
#endif
}
// Original P24A32V1 / P24V32V1 INT8 bytes, no model conversion.
// Read four consecutive signed bytes for each output channel. Keep
// two independent sums to reuse the fetched coefficients for two rows.
constexpr int PANEL=32;
#if defined(CH8_C3_DOT)
extern "C" void ch8_pair8(I*,I*,const B*,const B*,const B*,int,int);
extern "C" void ch8_single16(I*,const B*,const B*,int,int);
#endif
#if defined(CH8_S3_PIE)
#include "pie8.h"
/* mulhsu 是 RV32 指令：有符号 rs1 × 无符号 rs2，取积的高 32 位。
 * Xtensa 上没有这条指令，这里用 64 位乘法的低 64 位再做一次高字提取，
 * 结果与 mulhsu 逐位相同（乘法的低 64 位与有/无符号解释无关）。 */
static inline I mulhsu32(I a, U b)
{
    return I((U)(((W)(L)a * (W)b) >> 32));
}
#endif
#if defined(CH8_DBG_DUMP)
/* 测试台专用：把声学解码链路的中间量按槽位导出给串口（只在测试台编译）。 */
extern "C" { extern int32_t ch8_dd[32][200]; extern int32_t ch8_dd_cur; }
#endif
#if defined(CH8_DBG_KERNEL)
/* 测试台专用：在引擎里就地比对 PIE 内核与标量结果，记录前 4 个失配点。
 * rec = {which,k,n,idx,pie,scalar,x&15,w&15}，which 1=panel 2=pair 3=quad */
extern "C" {
extern int32_t ch8_kfail;
extern int32_t ch8_krec[4][8];
}
static inline void krec(int which,int k,int n,int idx,I pie,I sc,const B* x,const B* w){
    if(ch8_kfail<4){
        int32_t* r=ch8_krec[ch8_kfail];
        r[0]=which;r[1]=k;r[2]=n;r[3]=idx;r[4]=pie;r[5]=sc;
        r[6]=int(((uintptr_t)x)&15);r[7]=int(((uintptr_t)w)&15);
    }
    ++ch8_kfail;
}
static inline I kdot(const B* x,const B* w,int k){
    I s=0;for(int i=0;i<k;++i)s+=I(x[i])*I(w[i]);return s;
}
#endif
/* 模型权重在 Flash 里的布局是 C3 定点核的布局，不是行主序：
 * 一个面板有 n 个输出、k 个输入，按 4 个输入一组存放，组内字节序为
 * (输出, 组内输入)：byte = (i>>2)*(4*n) + 4*j + (i&3)。 */
static inline I wdot(const B* x,const B* w,int k,int n,int j){
    I acc=0;
    const B* p=w+4*j;
    const int g=k>>2;
    for(int t=0;t<g;++t,p+=4*n)
        acc+=I(x[4*t])*p[0]+I(x[4*t+1])*p[1]+I(x[4*t+2])*p[2]+I(x[4*t+3])*p[3];
    for(int i=g*4;i<k;++i)acc+=I(x[i])*w[(size_t)(i>>2)*(4*n)+4*j+(i&3)];
    return acc;
}
#if defined(CH8_C3_PACK)
static void dotpanel(I*,const B*,const B*,int,int) __attribute__((noinline));
#include "pair16.inc"
#endif
static __attribute__((noinline)) void dotpanel(I* __restrict a,const B* x,const B* w,int k,int n){
#if defined(CH8_DBG_KERNEL)
    {
        I sv[PANEL];
        for(int j=0;j<n&&j<PANEL;++j)sv[j]=wdot(x,w,k,n,j);
        if(!ch8_force_c){
            pie8_dotpanel(a,x,w,k,n);
            for(int j=0;j<n&&j<PANEL;++j)
                if(a[j]!=sv[j]){krec(1,k,n,j,a[j],sv[j],x,w+(size_t)j*k);break;}
        }else{
            for(int j=0;j<n&&j<PANEL;++j)a[j]=sv[j];
        }
        return;
    }
#endif
#if defined(CH8_S3_PIE)
    if(!ch8_force_c)return pie8_dotpanel(a,x,w,k,n);
#endif
#if defined(CH8_C3_DOT)
    if(n>0 && !(n&15) && k>0 && !(k&3))return ch8_single16(a,x,w,k,n);
#endif
    for(int j=0;j<n;++j)a[j]=wdot(x,w,k,n,j);
}
static __attribute__((noinline)) void dotpair24(I* __restrict a,I* __restrict b,
                       const B* x,const B* y,const B* w,int k,int n){
#if defined(CH8_DBG_KERNEL)
    {
        I sv[PANEL],tv[PANEL];
        for(int j=0;j<n&&j<PANEL;++j){
            sv[j]=wdot(x,w,k,n,j);
            tv[j]=wdot(y,w,k,n,j);
        }
        if(!ch8_force_c){
            pie8_dotpair(a,b,x,y,w,k,n);
            for(int j=0;j<n&&j<PANEL;++j){
                if(a[j]!=sv[j]){krec(2,k,n,j,a[j],sv[j],x,w+(size_t)j*k);break;}
                if(b[j]!=tv[j]){krec(2,k,n,j,b[j],tv[j],y,w+(size_t)j*k);break;}
            }
        }else{
            for(int j=0;j<n&&j<PANEL;++j){a[j]=sv[j];b[j]=tv[j];}
        }
        return;
    }
#endif
#if defined(CH8_S3_PIE)
    if(!ch8_force_c)return pie8_dotpair(a,b,x,y,w,k,n);
#endif
#if defined(CH8_C3_DOT)
    if(n>0 && !(n&7) && k>0 && !(k&3))return ch8_pair8(a,b,x,y,w,k,n);
#endif
    for(int j=0;j<n;++j){a[j]=wdot(x,w,k,n,j);b[j]=wdot(y,w,k,n,j);}
}
#if defined(CH8_S3_PIE)
/* 上游把 panel.inc 藏在 CH8_C3_PACK 里，但 Wide/Flow 路径无条件需要
 * bind_panel()（面板/渲染表暂存区）和 finish_single()（单路收尾）。
 * 这里单独引入；其中的 mulhsu 已换成 mulhsu32，可直接跑在 Xtensa 上。 */
#include "panel.inc"
#endif
template<int WAYS> static inline void batch_finish24(I* __restrict out,int n,const I* bias,const I* scale,
                                  const I* a,const I* b,const I* c,I x,I y,I z){
#if defined(CH8_C3_NORM)
    // In this model the two-way projection combines <=128 token
    // channels and 24 relative channels. Split the row scales at
    // bit 8. Delay rounding until both fractional products are added.
    // At row scales < 2^17, 152*128^2*512 < 2^31.
    if constexpr(WAYS==2){
        if((U(x)|U(y))<(1u<<17)){
            for(int j=0;j<n;++j){
                I hi=a[j]*(x>>8)+b[j]*(y>>8);
                I lo=a[j]*(x&255)+b[j]*(y&255);
                I t=hi+((lo+128)>>8);
                out[j]=bias[j]+rsh(L(t)*scale[j],18);
            }
            return;
        }
    }
#endif
    for(int j=0;j<n;++j){
        L v=L(a[j])*x;
        if constexpr(WAYS>1)v+=L(b[j])*y;
        if constexpr(WAYS>2)v+=L(c[j])*z;
        out[j]=bias[j]+rescale(v,scale[j]);
    }
}
template<int N> static __attribute__((noinline)) void linear24(I* dst,const B* w,int k,int o,
                  const I* bias,const I* scale,View a,int na,View b={},int nb=0,View c={}){
    I x[PANEL],y[PANEL],z[PANEL];
    for(int j=0;j<o;j+=PANEL){
        int n=imin(PANEL,o-j);
        auto* p=w+j*k;
        dotpanel(x,a.x,p,na,n);
        if constexpr(N>1)dotpanel(y,b.x,p+n*na,nb,n);
        if constexpr(N>2)dotpanel(z,c.x,p+n*(na+nb),k-na-nb,n);
        batch_finish24<N>(dst+j,n,bias+j,scale+j,x,y,z,a.scale,b.scale,c.scale);
    }
}
template<bool Add> inline void row24(I* dst,View a,int n){
    for(int i=0;i<n;++i)dst[i]=(Add?dst[i]:0)+a.value(i);
}
inline void accum24(I* dst,View a,int n){row24<true>(dst,a,n);}
inline void silu24(I* p,int n){for(int i=0;i<n;++i)p[i]=silu(p[i]);}
inline void gelu24(I* p,int n){for(int i=0;i<n;++i)p[i]=gelu(p[i]);}
inline void batch_silu24(I* p,int n){silu24(p,n);}
inline void batch_add24(I* p,View skip,int n){accum24(p,skip,n);}
struct Affine {
    int n,o;
    const B* w;
    const I *scale,*bias;
    void load(Reader& r,int in,int out) {
        n=in;o=out;w=r.bytes(n*o);scale=r.ints(o);bias=r.ints(o);
    }
    void apply(I* dst,View a)const{
        if(!(n&3))return linear24<1>(dst,w,n,o,bias,scale,a,n);
        for(int j=0;j<o;++j)
            dst[j]=bias[j]+rescale(L(wdot(a.x,w,n,o,j))*a.scale,scale[j]);
    }
    void pair(I* dst,View a,View b,int split)const{
        linear24<2>(dst,w,n,o,bias,scale,a,split,b,n-split);
    }
    void triple(I* dst,View a,View b,View c)const{
        linear24<3>(dst,w,n,o,bias,scale,a,n/3,b,n/3,c);
    }
};
template<int Ways> __attribute__((noinline))
static void batch_linear24(const Affine& m,I* a,I* b,View x,View u,View y={},View v={},View z={},View t={}){
    static_assert(Ways==1||Ways==3,"residual kernels");
    I ax[PANEL],bx[PANEL],ay[PANEL],by[PANEL],az[PANEL],bz[PANEL];
    const int k=m.n/Ways;
#if defined(CH8_C3_PACK)
    P16Plan<160> lanes[Ways];
    lanes[0].prep(x.x,u.x,k);
    if constexpr(Ways==3){
        lanes[1].prep(y.x,v.x,k);
        lanes[2].prep(z.x,t.x,k);
    }
#endif
    for(int j=0;j<m.o;j+=PANEL){
        const B* p=m.w+j*m.n;
        int n=imin(PANEL,m.o-j);
        const long long t_dot=esp_timer_get_time();
#if defined(CH8_C3_PACK)
        lanes[0].run(ax,bx,x.x,u.x,p,k,n);
#else
        dotpair24(ax,bx,x.x,u.x,p,k,n);
#endif
        if constexpr(Ways==3){
#if defined(CH8_C3_PACK)
        lanes[1].run(ay,by,y.x,v.x,p+k*n,k,n);
#else
        dotpair24(ay,by,y.x,v.x,p+k*n,k,n);
#endif
#if defined(CH8_C3_PACK)
        lanes[2].run(az,bz,z.x,t.x,p+2*k*n,k,n);
#else
        dotpair24(az,bz,z.x,t.x,p+2*k*n,k,n);
#endif
        }
        ch8_us_dot+=esp_timer_get_time()-t_dot;
        batch_finish24<Ways>(a+j,n,m.bias+j,m.scale+j,ax,ay,az,x.scale,y.scale,z.scale);
        batch_finish24<Ways>(b+j,n,m.bias+j,m.scale+j,bx,by,bz,u.scale,v.scale,t.scale);
    }
}
#ifdef CH8_C3_TILES
#include "quad32.inc"
#endif
struct Norm {
    int n; const B* gamma; I scale; const I* beta;
    void load(Reader& r,int count) {n=count;gamma=r.bytes(n);scale=r.integer();beta=r.ints(n);}
    void apply(I* a)const {
#if defined(CH8_C3_NORM)
        if(n<=144)return norm32<false>(a,n,gamma,scale,beta);
#endif
        L sum=0,var=0;
        for(int j=0;j<n;++j){a[j]=clip(a[j],-128*ONE,128*ONE);sum+=a[j];}
        I mean=divround(sum,n);
        for(int j=0;j<n;++j){a[j]-=mean;var+=L(a[j])*a[j];}
        // eps = 1e-5 in squared Q19 units. Work on the integer accumulator.
        I stdev=I(isqrt(W(var/n)+2748779));
        L inv=((L(1)<<(Q+25))+stdev/2)/stdev;
        for(int j=0;j<n;++j){
            I h=rsh(a[j]*inv,25);
            a[j]=h+rsh(L(h)*gamma[j]*scale,WB)+beta[j];
        }
    }
};
} // namespace ch8
