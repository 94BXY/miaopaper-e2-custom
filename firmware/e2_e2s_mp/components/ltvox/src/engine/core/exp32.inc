// Exact Q19 exponential. The range reduced Q30 input r has |r|<0.35.
// Every product passed to divround fits in int32 including +/-N/2.
// Evaluate a table knot and a small residual, then use the original
// series if a different last bit is possible after rounding.
template<int N> static constexpr I exp_step32(I r,I z){
    I d=rsh(L(r)*z,30);
    I q=0;
    if constexpr(N==1)q=d;
    else if constexpr((N&(N-1))==0)q=(d+N/2+(d>>31))>>(N==8?3:N==4?2:1);
    else q=(d+(d<0?-N/2:N/2))/N;
    z=(1<<30)+q;
    if constexpr(N>1)return exp_step32<N-1>(r,z);
    else return z;
}
struct ExpTable32 {
    I knot[721]={};
    constexpr ExpTable32(){
        for(int j=-360;j<=360;j++)knot[j+360]=exp_step32<8>(j*(1<<20),1<<30);
    }
};
static constexpr ExpTable32 exp_table32;
static __attribute__((noinline)) I exp_precise32(I r){
    return exp_step32<8>(r,1<<30);
}
inline I expq(I x){
    if(x<=-14*ONE)return 0;
    x=imin(x,8*ONE);
    I k=(x+(x<0?-LN2/2:LN2/2))/LN2;
    I r=I(U(x)*2048u-U(k)*744261118u);
    if(k<6){
        I j=(r+(1<<19))>>20;
        I d=r-j*(1<<20);
        I b=exp_table32.knot[j+360];
        I z=b+rsh(L(b)*(d+rsh(L(d)*d,31)),30);
        // The degree-8 reference and every knot differ from exp by <2
        // Q30 units each (Taylor remainder <0.34, geometric rounding
        // error <1.54). |d|<=2^-11 makes the quadratic residual error
        // <0.03, with <2 more units for its rounding and the product.
        // Use a conservative guard of 16 on BOTH sides of every boundary.
        int shift=11-k;
        U unit=1u<<shift,v=U(z)+(unit>>1);
        if(((v&(unit-1))-16u)<unit-32u)return I(v>>shift);
    }
    I z=exp_precise32(r);
    return k>=11?I(U(z)<<(k-11)):I((U(z)+(1u<<(10-k)))>>(11-k));
}
