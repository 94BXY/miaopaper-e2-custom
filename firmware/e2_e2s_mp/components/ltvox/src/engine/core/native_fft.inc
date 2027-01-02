struct Cplx {I r,i;};
// The Q19 mix clips symmetrically at +/-INT32_MAX, including INT32_MIN.
inline I clip_mix(L v){
    v+=ONE/2;
    const I hi=I(v>>32),q=I(v>>Q);
    if(U(hi)+(1u<<(Q-1))>=(1u<<Q))return hi<0?-2147483647:2147483647;
    return q+(q==(-2147483647-1));
}
inline I add_mix(I a,I b){
    I v=I(U(a)+U(b));
    if(((a^v)&(b^v))<0)return a<0?-2147483647:2147483647;
    return v+(v==(-2147483647-1));
}
inline I mul_safe(I a,I b){return clip_mix(L(a)*b);}
inline Cplx product(Cplx a,Cplx b) {
    return {clip_mix(L(a.r)*b.r-L(a.i)*b.i),clip_mix(L(a.r)*b.i+L(a.i)*b.r)};
}
inline void fft_reference(Cplx* x,bool inverse){
    for(int i=1,j=0;i<512;++i) {
        int b=256;
        for(;j&b;b>>=1)j^=b;
        j|=b;
        if(i<j){Cplx t=x[i];x[i]=x[j];x[j]=t;}
    }
    // Q19 butterfly with Q30 roots. Normalize one bit per inverse stage.
    for(int span=1;span<512;span*=2) {
        U step=0x80000000u/U(span);
        if(!inverse)step=0u-step;
        U t=0;
        for(int j=0;j<span;++j,t+=step) {
            I c=cos30(t),s=sin30(t);
            for(int i=j;i<512;i+=2*span){
                Cplx a=x[i],b=x[i+span];
                L r=(L(b.r)*c-L(b.i)*s+(1<<29))>>30;
                L h=(L(b.r)*s+L(b.i)*c+(1<<29))>>30;
                x[i]={sat((a.r+r+inverse)>>int(inverse)),sat((a.i+h+inverse)>>int(inverse))};
                x[i+span]={sat((a.r-r+inverse)>>int(inverse)),sat((a.i-h+inverse)>>int(inverse))};
            }
        }
    }
}
#include "fft32.inc"
