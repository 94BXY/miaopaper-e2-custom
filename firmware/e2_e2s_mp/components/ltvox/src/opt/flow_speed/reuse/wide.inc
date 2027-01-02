#if defined(CH8_C3_PACK)
// Additional dense decoder path. Only active for 8 real adjacent rows
// whose four exact signed-pair proofs all accept each 16-channel group.
// S3 版：没有 C3 的 packed-MAC 汇编，这一段整体关闭（数值不受影响，
// 只是少了一条“8 行一起乘”的加速分支）。
extern "C" void ch8_oct32(I*,const void*,const B*,int,const U*,U,U,U,U);
static_assert(sizeof(P16Plan<160>)==764 && PANEL==32);
static __attribute__((noinline,section(".iram1.ch8_oct"))) bool try_oct(
        I* out,const P16Plan<160>* p,const B* w,int k){
    const auto* m=p16_info(w,k,32);
    if(!m)return false;
    const U* t=p16_limit+m->base;
    const int groups=k/16;
    U split[10],count[4];
    bool firstHalf=false;
    #pragma GCC unroll 4
    for(int i=0;i<4;++i){
        const auto* v=p[i].metric;
        if(v[0]>t[0]){
            if(v[1]>t[1]||v[2]>t[2])return false;
            firstHalf=true;
        }
    }
    // When the first tile is split, start all four pairs on its low
    // half. A full-group Cauchy proof also bounds each of its halves.
    split[0]=firstHalf?0x80000000u:0u;
    #pragma GCC unroll 4
    for(int i=0;i<4;++i)count[i]=((U(groups)+U(firstHalf))<<8)+17-U(p[i].raw);
    for(int g=1;g<groups;++g){
        U bits=0;
        const U b=t[g*3];
        #pragma GCC unroll 4
        for(int i=0;i<4;++i){
            const U* v=p[i].metric+g*3;
            if(v[0]>b){
                if(v[1]>t[g*3+1] || v[2]>t[g*3+2])return false;
                count[i]+=256;
                bits|=1u<<i;
            }
        }
        split[g]=bits;
    }
    ch8_oct32(out,p,w,groups,split,count[0],count[1],count[2],count[3]);
    return true;
}
#endif // CH8_C3_PACK

#if defined(CH8_C3_NORM) && defined(CH8_C3_STAGED)
struct WidePost {
    // Decoder normalization runs before any projection writes y[]. Reuse
    // two rows there for the gamma multipliers and an unpacked vector.
    static inline bool prepare(const Norm& m,I* gains){
        if(m.n!=144 || U(m.scale)>=(1u<<19))return false;
        for(int j=0;j<144;++j)
            gains[j]=I(U((1<<26)+m.scale*m.gamma[j])<<5);
        return true;
    }
    static __attribute__((noinline)) void norm(const I* __restrict beta,const I* __restrict gains,
            const Row<144>& input,Row<144>& out,I* __restrict data) {
        const I xs=input.scale;
        I sumq=0,sq=0;
        #pragma GCC unroll 8
        for(int j=0;j<144;++j){
            I q=input.x[j];sumq+=q;sq+=q*q;
        }
        const L sum=L(sumq)*xs;
        const I mean=divround(sum,144);
        const L var=L(sq)*xs*xs+(L(mean)*144-2*sum)*mean;
        const I stdev=I(isqrt(W(var/144)+2748779));
        const L inv=((L(1)<<(Q+25))+stdev/2)/stdev;

        // h = (q*A+B)>>25, with signed 8-bit q in [-127,127]. Split at
        // the radix point and center the remainders so q*al+bl fits in
        // int32_t, even for inv larger than 32 bits. The high sum is
        // evaluated modulo 2^32. Its final value h fits in signed Q19.
        const L A=L(xs)*inv,Bias=-L(mean)*inv+(1<<24);
        const U ah=U((A+(1<<24))>>25),bh=U((Bias+(1<<24))>>25);
        const I al=I(U(A)-(ah<<25)),bl=I(U(Bias)-(bh<<25));
        I hi=0,lo=0;
        #pragma GCC unroll 2
        for(int j=0;j<144;++j){
            I q=input.x[j];
            I h=I(U(q)*ah+bh+U((q*al+bl)>>25));
            // h is bounded by 6.31e6. With gains in unsigned Q31,
            // mulhsu(4*h,gain) retains exactly one rounding bit.
            I t;
            __asm__("mulhsu %0,%1,%2":"=r"(t):"r"(U(h)<<2),"r"(U(gains[j])));
            I v=beta[j]+((t+1)>>1);
            data[j]=v;
            hi=imax(hi,v);lo=imin(lo,v);
        }
        out.z=0;
        quant(data,144,out.x,out.scale,out.sum,imax(hi,-lo));
    }

    // Index directly by signed x. Mirroring an interval changes a half-up
    // interpolation to half-down: -floor((D*(16384-r)+8192)/16384)
    // equals -D + floor((D*r+8191)/16384). The table keeps the original
    // Q19 base in the low bits and the interval slope in the high bits.
    static constexpr int K=444,Edge=K*16384-8192;
    struct Gates {
        U t[2*K]{};
        constexpr Gates(){
            for(int k=0;k<K;++k){
                U slope=U(sig_lut[k+1]-sig_lut[k])<<19;
                t[K+k]=slope | U(sig_lut[k]);
                t[K-1-k]=slope | U(ONE-sig_lut[k+1]);
            }
        }
        constexpr bool valid()const{
            for(int k=0;k<K;++k)if((t[K+k]>>19)!=U(sig_lut[k+1]-sig_lut[k]))return false;
            return sig_lut[K]==ONE && sig_lut[K-1]==ONE-1;
        }
    };
    static inline I activate(I x){
        static constexpr Gates lut{};
        static_assert(lut.valid(),"SiLU interpolation table changed");
        // Only the final interval can round up to ONE. Exclude that tail
        // before shifting so the gate always fits in 19 bits.
        if(U(x)+Edge-1>=2*Edge-1)return imax(x,0);
        const U t=lut.t[(x>>14)+K];
        const U gate=(t+((((t>>19)*(U(x)&16383u))+8192u+U(x>>31))>>14))<<13;
        I hi;
        __asm__("mulhsu %0,%1,%2":"=r"(hi):"r"(x+x),"r"(gate));
        return (hi+1)>>1;
    }
    static __attribute__((noinline)) void quant(const I* src,int n,B* dst,I& scale,I& sum,I peak){
        // A positive reciprocal is monotone. Negative ties round toward zero,
        // so q34hi(peak) also bounds abs(q34hi(-peak)).
        if(peak<572 || peak>0x7fffffff-63){
            I z;
            pack32(src,n,dst,scale,z,sum,false);
            return;
        }
        scale=(peak+63)/127;
        U inv=reciprocal34(U(scale));
        sum=q34hi(peak,inv)<=127?narrow32<false,false>(dst,src,n,inv,0)
                                :narrow32<false,true>(dst,src,n,inv,0);
    }
    static __attribute__((noinline)) void hidden(Row<160>& row,I* data,int n){
        I hi=0,lo=0;
        #pragma GCC unroll 2
        for(int j=0;j<n;++j){
            I v=activate(data[j]);
            hi=imax(hi,v);lo=imin(lo,v);
            data[j]=v;
        }
        row.z=0;
        quant(data,n,row.x,row.scale,row.sum,imax(hi,-lo));
    }
    static __attribute__((noinline)) void add(Row<144>& row,I* __restrict data,int n,View skip){
        I hi=0,lo=0;
        const I offset=skip.z*skip.scale;
        #pragma GCC unroll 4
        for(int j=0;j<n;++j){
            I v=data[j]+skip.x[j]*skip.scale-offset;
            hi=imax(hi,v);lo=imin(lo,v);
            data[j]=v;
        }
        row.z=0;
        quant(data,n,row.x,row.scale,row.sum,imax(hi,-lo));
    }
};
#endif

// Reorder computation across time only. A panel is shared across many
// unchanged four-row kernels. All products, sums and rounding are identical.
// The C3 firmware supplies this scratch, aligned to 16 and free during the
// acoustic pass. Access to the model is serialized by the calling firmware.
#ifndef CH8_WIDE_FRAMES
#define CH8_WIDE_FRAMES 32
#endif


struct Wide {
    static constexpr int W=CH8_WIDE_FRAMES;
    static_assert(W>=12 && W%4==0,"four-row tiles and at least one convolution window");
    // The first four slots hold the residual delay. Consume slots[4-g+i]
    // in descending order before overwriting slots[4+i].
    Row<144> slots[W+4];
    struct NormRows {
        Row<144> rows[W+8];
        static void* operator new(size_t,void* p)noexcept{return p;}
    };
    struct HiddenRows {
        Row<160> rows[W];
        static void* operator new(size_t,void* p)noexcept{return p;}
    };
    union { NormRows normalized; HiddenRows projected; };
    Row<144>* start_norm(){return (new(&normalized) NormRows)->rows;}
    Row<160>* start_hidden(){return (new(&projected) HiddenRows)->rows;}
    I y[W][160];
    View inputs[3][W];
    // One bank for each input-row parity. Even gaps need only one bank.
    // For odd g the two outer banks are displaced by g pairs, followed by
    // the middle bank. Layer gaps never exceed four rows.
    P16Plan<160> plan[W+4];
    int gap;

    static void* operator new(size_t,void* p)noexcept{return p;}
    static Wide& acquire(){return *new(ch8_wide_buf) Wide;}
    static Wide& active(){return *reinterpret_cast<Wide*>(ch8_wide_buf);}

    // Split each input scale at Q8 before weighting the three taps.
    // By k<=160 and 0<=scale<65536 both byte sums are bounded by
    // 3*160*128*128*255+128 < 2^31. Their recombination, including
    // rounding, is bounded by 3*160*128*128*65535/256+1 < 2^31.
    static inline void finish3(I* __restrict out,int n,const I* bias,const I* scale,
                              const I* a,const I* b,const I* c,I x,I y,I z,bool small){
        if(small){
            const I xl=x&255,yl=y&255,zl=z&255;
            const I xh=x>>8,yh=y>>8,zh=z>>8;
            for(int j=0;j<n;++j){
                const I u=a[j],v=b[j],w=c[j];
                const I lo=u*xl+v*yl+w*zl;
                const I hi=u*xh+v*yh+w*zh;
                const I t=hi+((lo+128)>>8);
                /* 原为 RV32 的 mulhsu；S3 上走逐位等价实现。 */
                const I r=mulhsu32(t,U(scale[j])<<15);
                out[j]=bias[j]+((r+1)>>1);
            }
        }else batch_finish24<3>(out,n,bias,scale,a,b,c,x,y,z);
    }

    // 'count' valid rows followed, if needed, by copies of the last row
    // confined to the last four-row kernel. Never commit a padded result.
    template<int Ways> CH8_HOT(affine)
    void affine(const Affine& m,int count){
        const int g=Ways==3?gap:0;
        const int k=m.n/Ways,tiles=(count+3)/4;
        ch8_preload(m.w,m.n*imin(PANEL,m.o));
        U maxrow=0;
        const int pairs=(count+1)/2;
        const int offset[3]={0,(g&1)?W/2+g:g/2,g};
        const int step=(g&1)?g:g/2;
        for(int a=Ways-1;a>=0;--a){
            for(int i=0;i<count;++i)maxrow|=U(inputs[a][i].scale);
            const bool overlap=Ways==3 && a+1+(g&1)<3 && pairs>step;
            if(count&1){
                // If a following tap has a real second row for the last
                // pair, use that same row as the discarded padded input.
                inputs[a][count]=overlap?inputs[a+1+(g&1)][count-2*step]:inputs[a][count-1];
            }
            const int fresh=overlap?step:pairs;
            for(int q=0;q<fresh;++q)
                plan[offset[a]+q].prep(inputs[a][2*q].x,inputs[a][2*q+1].x,k);
        }
        for(int j=0;j<m.o;j+=PANEL){
            const int n=imin(PANEL,m.o-j);
            U maxw=0;
            for(int i=0;i<n;++i)maxw|=U(m.scale[j+i]);
            const bool small=k<=160 && maxrow<65536u && maxw<(Ways==3?131072u:262144u);
            const B* w=m.w+j*m.n;
#ifdef CH8_C3_PANEL_CACHE
            w=cache_panel(w,k*n*Ways);
            if(j+n<m.o)ch8_preload(m.w+(j+n)*m.n,m.n*imin(PANEL,m.o-j-n));
#endif
            for(int q=0;q<tiles;q+=2){
                I tmp[Ways][8*PANEL];
                const int rem=count-4*q;
                for(int a=0;a<Ways;++a){
                    auto* pp=plan+offset[a]+2*q;
                    const auto* v=inputs[a]+4*q;
                    const auto* w0=w+a*k*n;
#if defined(CH8_C3_PACK)
                    if(n==32 && rem>=8 && (k==144||k==160) && try_oct(tmp[a],pp,w0,k))continue;
#endif
                    QuadPlan<160>::run_rows_view(pp,tmp[a],v,w0,k,n,rem);
                    if(rem>4)QuadPlan<160>::run_rows_view(pp+2,tmp[a]+4*PANEL,v+4,w0,k,n,rem-4);
                }
                for(int u=0;u<8 && u<rem;++u){
                    const int i=q*4+u,z=u*PANEL;
                    if constexpr(Ways==3)
                        finish3(y[i]+j,n,m.bias+j,m.scale+j,tmp[0]+z,tmp[1]+z,tmp[2]+z,
                            inputs[0][i].scale,inputs[1][i].scale,inputs[2][i].scale,small);
                    else if(small)
                        finish_single<1>(y[i]+j,n,m.bias+j,m.scale+j,tmp[0]+z,inputs[0][i].scale);
                    else
                        batch_finish24<1>(y[i]+j,n,m.bias+j,m.scale+j,tmp[0]+z,nullptr,nullptr,
                            inputs[0][i].scale,0,0);
                }
            }
        }
    }
    void residual(const Residual& m,int count,int offset){
        const int g=m.gap;
        auto* norm=normalized.rows;
        for(int i=0;i<count;++i){
            inputs[0][i]=norm[offset+i].view();
            inputs[1][i]=norm[offset+i+g].view();
            inputs[2][i]=norm[offset+i+2*g].view();
        }
        gap=g;
        affine<3>(m.up,count);
        // The upper projection has consumed all normalized input rows.
        auto* hidden=start_hidden();
        for(int i=0;i<count;++i){
#if defined(CH8_C3_NORM) && defined(CH8_C3_STAGED)
            WidePost::hidden(hidden[i],y[i],m.up.o);
#else
            batch_silu24(y[i],m.up.o);
            hidden[i].pack(y[i],m.up.o);
#endif
            inputs[0][i]=hidden[i].view();
        }
        affine<1>(m.down,count);
    }
};
#ifndef CH8_WIDE_BYTES
#define CH8_WIDE_BYTES 83968
#endif
static_assert(sizeof(Wide)<=CH8_WIDE_BYTES,"adjust allocated ch8_wide_buf for this batch size");
