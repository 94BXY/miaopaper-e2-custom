// RV32-only exact path. Keep the Q30 complex rotations in int64_t.
// Bounding |re| and |im| by 2^21 (forward) or 2^29 (inverse) bounds
// the initial norm by 1.415 times that limit. At every stage the root
// norm is <= 1+2^-26 and rounding adds <2 units to the norm. Nine forward
// stages, or one unscaled inverse butterfly before halving, stay <1.53e9.
// Thus no saturation can occur. The original wide path handles other inputs.
constexpr bool fft32_roots_ok(){
    if(sine_lut[0]!=0 || sine_lut[1024]!=(1<<30))return false;
    for(int j=0;j<=1024;j+=8){
        L a=sine_lut[j],b=sine_lut[1024-j];
        if(a*a+b*b>(L(1)<<60)+(L(1)<<35))return false;
    }
    return true;
}
static_assert(fft32_roots_ok(),"Q30 root bound invalid");
struct SwapTable32 {
    uint16_t index[480]={};
    constexpr SwapTable32(){
        int count=0;
        for(int i=0;i<512;++i){
            int j=0;
            for(int k=0;k<9;++k)j=2*j+((i>>k)&1);
            if(i<j){index[count++]=i;index[count++]=j;}
        }
    }
};
static constexpr SwapTable32 swap32;
template<bool Back> static inline I scaled32(I x){
    if constexpr(Back)return (x+1)>>1;
    return x;
}
template<bool Back> static inline void butterfly32(Cplx& p,Cplx& q,I r,I h){
    I a=p.r,b=p.i;
    p={scaled32<Back>(a+r),scaled32<Back>(b+h)};
    q={scaled32<Back>(a-r),scaled32<Back>(b-h)};
}
template<bool Back> static __attribute__((noinline)) void fft32(Cplx* x){
    constexpr U limit=U(1)<<(Back?29:21);
    U outside=0;
    for(int i=0;i<512;++i)outside|=(U(x[i].r)+limit)|(U(x[i].i)+limit);
    if(outside>=2*limit)return fft_reference(x,Back);
    for(int i=0;i<480;i+=2){
        int a=swap32.index[i],b=swap32.index[i+1];
        Cplx t=x[a];x[a]=x[b];x[b]=t;
    }
    for(int span=1,step=2048;span<512;span*=2,step>>=1){
        for(int i=0;i<512;i+=2*span){
            Cplx& b=x[i+span];
            butterfly32<Back>(x[i],b,b.r,b.i);
        }
        if(span==1)continue;
        const int half=span>>1;
        for(int i=half;i<512;i+=2*span){
            Cplx& b=x[i+span];
            butterfly32<Back>(x[i],b,Back?-b.i:b.i,Back?b.r:-b.r);
        }
        for(int j=1;j<span;++j){
            if(j==half)continue;
            int t=j*step;
            I c=t<1024?sine_lut[1024-t]:-sine_lut[t-1024];
            I s=sine_lut[t<1024?t:2048-t];
            if(!Back)s=-s;
            for(int i=j;i<512;i+=2*span){
                Cplx& b=x[i+span];
                I r=rsh(L(b.r)*c-L(b.i)*s,30);
                I h=rsh(L(b.r)*s+L(b.i)*c,30);
                butterfly32<Back>(x[i],b,r,h);
            }
        }
    }
}
inline void fft512(Cplx* x,bool inverse){
    if(inverse)fft32<true>(x);
    else fft32<false>(x);
}

// The excitation is real. Only its first 257 bins are consumed by mix().
// Keep bins [0,length/2] per butterfly block. For an interior pair j,
// span-j the rotated terms are (r,h),(-r,h) before rounding. A Q30
// half-way tie in r would destroy exact conjugacy, so restart from the
// untouched real samples on that special case. Zero and quarter rotations
// are exact. No imaginary component is discarded at a needed output.
struct Reverse7 {
    uint8_t addr[128]={};
    constexpr Reverse7(){
        for(int i=0;i<128;++i){
            int a=i,b=0;
            for(int k=0;k<7;++k){b=b*2+(a&1);a>>=1;}
            addr[i]=b;
        }
    }
};
static constexpr Reverse7 reverse7;
static __attribute__((noinline)) void real32_slow(Cplx* x,const I* real){
    for(int j=0;j<512;++j)x[j]={real[j],0};
    fft_reference(x,false);
}
static __attribute__((noinline)) void real32(Cplx* x,const I* real){
    // For any subtree the sum of absolute real inputs bounds its exact
    // unrounded output norm. Nine twiddles at <=1+2^-26, plus <=511
    // rounding units, increase even an INT32_MAX bound by less than 1024.
    // Leave room to multiply both real and imaginary operands by four.
    // The 2048-unit margin also covers accumulated Q30 roundoff.
    U room=(1u<<29)-2048;
    for(int j=0;j<512;++j){
        I v=real[j];
        U mag=v<0?0u-U(v):U(v);
        if(mag>room)return real32_slow(x,real);
        room-=mag;
    }
    for(int j=0;j<128;++j){
        const I* p=real+reverse7.addr[j];
        I a=p[0],b=p[256],c=p[128],d=p[384];
        I e=a+b,f=a-b,g=c+d;
        x[4*j]={e+g,0}; x[4*j+1]={f,d-c}; x[4*j+2]={e-g,0};
    }
    for(int span=4,step=512;span<512;span*=2,step>>=1){
        int half=span>>1;
        for(int i=0;i<512;i+=2*span){
            I a=x[i].r,b=x[i+span].r;
            x[i].r=a+b;
            x[i+span]={a-b,0};
            x[i+half].i=-x[i+span+half].r;
        }
        for(int j=1;j<half;++j){
            int t=j*step;
            I c=sine_lut[1024-t],s=sine_lut[t];
            for(int i=j;i<512;i+=2*span){
                Cplx a=x[i],b=x[i+span];
                I p=b.r*4,q=b.i*4;
                L y=L(p)*c+L(q)*s,w=L(q)*c-L(p)*s;
                if(U(y)==0x80000000u)return real32_slow(x,real);
                I r=I(y>>32)+I(U(y)>>31),h=I(w>>32)+I(U(w)>>31);
                x[i]={a.r+r,a.i+h};
                x[i+span-2*j]={a.r-r,h-a.i};
            }
        }
    }
}

// The inverse's input is a Hermitian spectrum except for bins 0 and 256.
// Its consumers read only the real channel. Fuse bit reversal and the
// first two stages, then skip the unused imaginary output of the leading
// block at each stage. That block only appears as the unrotated LHS at
// every later stage, so none of its imaginary parts affect a real output.
static __attribute__((noinline)) void inverse32_slow(Cplx* x,const I* bins){
    for(int j=0;j<=256;++j){
        x[j]={bins[j],bins[j+257]};
        if(j&&j<256)x[512-j]={x[j].r,-x[j].i};
    }
    fft_reference(x,true);
}
static inline Cplx half32_add(Cplx a,Cplx b){return {(a.r+b.r+1)>>1,(a.i+b.i+1)>>1};}
static inline Cplx half32_sub(Cplx a,Cplx b){return {(a.r-b.r+1)>>1,(a.i-b.i+1)>>1};}
static inline void inverse32_head(Cplx* p,Cplx a,Cplx b,Cplx c,Cplx d){
    Cplx e=half32_add(a,b),f=half32_sub(a,b),g=half32_add(c,d),h=half32_sub(c,d);
    p[0]=half32_add(e,g);p[2]=half32_sub(e,g);
    p[1]=half32_add(f,{-h.i,h.r});p[3]=half32_sub(f,{-h.i,h.r});
}
struct InverseTable {
    Cplx root[256]={};
    constexpr InverseTable(){
        for(int j=0;j<256;++j){
            int t=j*8;
            root[j]={t<=1024?sine_lut[1024-t]:-sine_lut[t-1024],sine_lut[t<1024?t:2048-t]};
        }
    }
};
static constexpr InverseTable inverse_table;
// The bound is an OR over U(v)+2^27 of every real and imaginary bin.
// Every inverse stage halves the rounded sums, so the max complex norm
// throughout stays below 1.415*2^27 + 1024. Thus b*8 fits int32, and
// mul-high of the complex product retains the full Q30 rounding bit.
static inline void inverse_pair(I& a,I& b,I hi){
    I t=a*2;
    // Exact ceil((a +/- ceil(hi/2))/2), including negative ties.
    a=(t+hi+3)>>2;
    b=(t-hi+2)>>2;
}
static __attribute__((noinline)) void inverse32(Cplx* x,const I* bins,U bound){
    if(bound>=(1u<<28))return inverse32_slow(x,bins);
    const I *r=bins,*u=r+257;
    inverse32_head(x,{r[0],u[0]},{r[256],u[256]},{r[128],u[128]},{r[128],-u[128]});
    for(int j=1;j<128;++j){
        int s=reverse7.addr[j];
        inverse32_head(x+4*j,{r[s],u[s]},{r[256-s],-u[256-s]},
                              {r[128+s],u[128+s]},{r[128-s],-u[128-s]});
    }
    for(int span=4,step=64;span<512;span*=2,step>>=1){
        const int half=span>>1;
        for(int i=0;i<512;i+=span*2){
            Cplx& b=x[i+span];
            butterfly32<true>(x[i],b,b.r,b.i);
            Cplx& c=x[i+span+half];
            butterfly32<true>(x[i+half],c,-c.i,c.r);
        }
        for(int j=1;j<span;++j){
            if(j==half)continue;
            Cplx root=inverse_table.root[j*step];
            I c=root.r,s=root.i;
            Cplx& b=x[j+span];
            I r0=I((L(b.r*8)*c-L(b.i*8)*s)>>32);
            inverse_pair(x[j].r,b.r,r0);
            for(int i=j+2*span;i<512;i+=2*span){
                Cplx& v=x[i+span];
                I p=v.r*8,q=v.i*8;
                I re=I((L(p)*c-L(q)*s)>>32);
                I im=I((L(p)*s+L(q)*c)>>32);
                inverse_pair(x[i].r,v.r,re);
                inverse_pair(x[i].i,v.i,im);
            }
        }
    }
}
