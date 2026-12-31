// 有符号 x 无符号取积高 32 位。RV32 有 mulhsu 指令，Xtensa 没有；
// 这里用 64 位乘法做逐位等价实现（低 64 位与有无符号解释无关）。
static inline I mulhsu32n(I a,U b){ return I((U)(((W)(L)a*(W)b)>>32)); }
// Signed int32 times unsigned Q34 reciprocal. Discarding the bottom 32
// product bits before adding 2 gives the same rounded >>34 as the wide path.
inline I q34hi(I x,U inv){
    I hi;
    hi=mulhsu32n(x,inv);
    return (hi+2)>>2;
}
// For dynamic scales s>4 the Q34 reciprocal fits an unsigned word.
// Split 2^34 into 4*UINT32_MAX+4. The residual numerator is below 4.5s,
// and any int32 activation span gives s < 17000000. No 64-bit division.
inline U reciprocal34(U s){
    U q=0xffffffffu/s;
    U rem=0xffffffffu-q*s;
    return q*4+(rem*4+4+s/2)/s;
}
// Spectrum rows are only 1, 2 or 4 channels. They never require a zero point.
template<int N> inline void pack_tiny32(const I* src,B* dst,I& scale){
    I lo=0,hi=0;
    for(int j=0;j<N;++j){lo=imin(lo,src[j]);hi=imax(hi,src[j]);}
    scale=imax(1,(imax(hi,-lo)+63)/127);
    if(scale>4){
        U inv=reciprocal34(U(scale));
        for(int j=0;j<N;++j)dst[j]=B(clip(q34hi(src[j],inv),-127,127));
    }else{
        L inv=((L(1)<<34)+scale/2)/scale;
        for(int j=0;j<N;++j)dst[j]=B(clip(rsh(src[j]*inv,34),-127,127));
    }
}
template<bool Asym,bool Clamp>
static __attribute__((noinline)) I narrow32(B* __restrict out,const I* in,int n,U inv,I zero){
    I sum=0;
    #pragma GCC unroll 4
    for(int j=0;j<n;++j){
        I q=q34hi(in[j],inv);
        if constexpr(Asym)q+=zero;
        if constexpr(Clamp)q=clip(q,Asym?-128:-127,127);
        out[j]=B(q);
#ifdef CH8_C3_STAGED
        // Symmetric projections consume only x and scale.
        if constexpr(Asym)sum+=q;
#else
        sum+=q;
#endif
    }
    return Asym?sum-zero*n:sum;
}
static __attribute__((noinline)) void pack32(const I* src,int n,B* dst,I& s,I& z,I& sum,bool asym){
    I lo=0,hi=0;
    #pragma GCC unroll 4
    for(int j=0;j<n;++j){lo=imin(lo,src[j]);hi=imax(hi,src[j]);}
    s=asym?imax(1,divround(L(hi)-lo,255)):imax(1,(imax(hi,-lo)+63)/127);
    z=asym?clip(divround(-lo,s)-128,-128,127):0;
    if(s>4){
        U inv=reciprocal34(U(s));
        // A positive reciprocal is monotone. Testing just the endpoints
        // proves that all channels fit even when the reciprocal rounded up.
        if(asym){
            bool fit=q34hi(lo,inv)+z>=-128 && q34hi(hi,inv)+z<=127;
            sum=fit?narrow32<true,false>(dst,src,n,inv,z):narrow32<true,true>(dst,src,n,inv,z);
        }else{
            bool fit=q34hi(lo,inv)>=-127 && q34hi(hi,inv)<=127;
            sum=fit?narrow32<false,false>(dst,src,n,inv,0):narrow32<false,true>(dst,src,n,inv,0);
        }
    }else{
        L reciprocal=((L(1)<<34)+s/2)/s;
        sum=0;
        for(int j=0;j<n;++j){
            I q=clip(rsh(src[j]*reciprocal,34)+z,asym?-128:-127,127);
            dst[j]=B(q);sum+=q-z;
        }
    }
}

// Centered norm in two passes, retaining the original rounded mean. Clip
// before both sums. For n<=144 and |x|<=2^26 all totals fit in int64_t.
template<bool Packed,class T,bool Narrow>
static __attribute__((noinline)) void norm_scale32(I* __restrict a,int n,const B* __restrict input,I xs,
        const B* __restrict gamma,I scale,const I* __restrict beta,I mean,T inv){
    #pragma GCC unroll 4
    for(int j=0;j<n;++j){
        // |h|<=6.31e6, so the intermediate quotient fits in 32 bits
        // with one additional rounding bit and h*gamma fits in int32_t.
        I h;
        if constexpr(Narrow){
            // Values lie in [-2^26,2^26]. A mean at either extreme
            // cannot include the opposite extreme for n<=144. Thus
            // |t-mean|<2^27. Four bits on either operand turn >>24
            // into a signed by unsigned high-word product.
            I delta=Packed ? I(input[j])*(xs*16)-mean*16 : (a[j]-mean)*16;
            I high;
            high=mulhsu32n(delta,U(inv)<<4);
            h=(high+1)>>1;
        }else{
            I t=Packed?I(input[j])*xs:a[j];
            h=(I((L(t-mean)*inv)>>24)+1)>>1;
        }
        I weight=h*gamma[j];
        I v;
        if constexpr(Narrow){
            I hi;
            hi=mulhsu32n(weight,U(scale)<<7);
            v=(hi+1)>>1;
        }else v=rsh(L(weight)*scale,WB);
        a[j]=h+v+beta[j];
    }
}
template<bool Packed>
static __attribute__((noinline)) void norm32(I* a,int n,const B* gamma,I scale,const I* beta,
                                             const B* input=nullptr,I xs=0){
    L sum=0,squares=0;
    if constexpr(Packed){
        I sumq=0,sq=0;
        #pragma GCC unroll 8
        for(int j=0;j<n;++j){
            I q=input[j];sumq+=q;sq+=q*q;
        }
        sum=L(sumq)*xs;
        squares=L(sq)*xs*xs;
    }else{
        #pragma GCC unroll 4
        for(int j=0;j<n;++j){
            I x=a[j];
            if(U(x)+128*ONE>256*ONE)a[j]=x=x<0?-128*ONE:128*ONE;
            sum+=x;
            squares+=L(x)*x;
        }
    }
    I mean=divround(sum,n);
    L var=squares+(L(mean)*n-2*sum)*mean;
    I stdev=I(isqrt(W(var/n)+2748779));
    L inv=((L(1)<<(Q+25))+stdev/2)/stdev;
    if(inv<=0x0fffffff && U(scale)<(1u<<25))
        norm_scale32<Packed,I,true>(a,n,input,xs,gamma,scale,beta,mean,I(inv));
    else norm_scale32<Packed,L,false>(a,n,input,xs,gamma,scale,beta,mean,inv);
}

template<size_t N> constexpr bool activation_bounds(const I (&table)[N]){
    for(size_t j=1;j<N;++j){
        if(table[j]<table[j-1] || table[j]-table[j-1]>8192)return false;
    }
    return table[0]==ONE/2 && table[N-1]==ONE;
}
static_assert(activation_bounds(sig_lut)&&activation_bounds(cdf_lut),"activation LUT bounds changed");
template<size_t N> inline I activate32(I x,const I (&table)[N]){
    U a=x<0?0u-U(x):U(x);
    U k=a>>14;
    if(k>=N-1)return x<0?0:x;
    I y=table[k]+(((table[k+1]-table[k])*I(a&16383)+8192)>>14);
    if(y==ONE)return x<0?0:x;
    // y and ONE-y are both in (0,2^19), so the multiplier is unsigned.
    // hi=floor(x*gate/2^18), even for negative x. Round only at Q19.
    I hi;
    U multiplier=U(x<0?ONE-y:y)<<13;
    hi=mulhsu32n(x+x,multiplier);
    return (hi+1)>>1;
}

inline I rescale32(L d,I s){
    // Compute the low 64 bits of a signed 64x32 product without a
    // sign-extension multiply. Only bits 18..49 survive the Q26 shift.
    L t=(d+128)>>8;
    U lo=U(t)*U(s);
    I hi;
    hi=mulhsu32n(s,U(t));
    U top=U(hi)+U(t>>32)*U(s);
    U rounded=lo+(1u<<17);
    top+=U(rounded<lo);
    return I((top<<14)|(rounded>>18));
}
