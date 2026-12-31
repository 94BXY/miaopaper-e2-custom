// The scheduler constrains each phone to 1..128 frames. A whole
// syllable or word can be longer, so keep the generic width path.
// Use the model's own exact arithmetic at compile time, including
// ratio rounding *before* taking logs or the exponential.
struct RelativeTable32 {
    I duration[129]={}, width[2][129]={}, decay[42]={};
    constexpr RelativeTable32(){
        for(int i=0;i<=128;++i){
            duration[i]=lnq(ratio(i,10));
            width[0][i]=lnq(ratio(i,14));
            width[1][i]=lnq(ratio(i,20));
        }
        for(int i=0;i<42;++i)decay[i]=exp_reference(-ratio(2*i+1,6));
    }
};
static constexpr RelativeTable32 relative_table32;
// For odd distances beyond 83 half-frames exp_reference clamps to 0.
inline I decay32(I distance){
    return U(distance)<84u ? relative_table32.decay[distance>>1] : 0;
}
