// One private panel per in-flight projection. Inputs and the model are
// immutable. Keep the original address so a checked packed MAC can use
// the exact per-group bounds generated for that slice of the model.
static B* panel_data;
static unsigned panel_capacity;
static const B* panel_origin;
static U panel_size;
static void bind_panel(void* memory, unsigned capacity) {
    panel_data=static_cast<B*>(memory);
    panel_capacity=capacity;
    panel_size=0;
}

static CH8_HOT(panel)
const B* cache_panel(const B* source, int bytes) {
    if (U(bytes)>panel_capacity || (bytes&31) || (uintptr_t(source)&3)) return source;
    panel_origin=source;
    panel_size=U(bytes);
    const U* in=reinterpret_cast<const U*>(source);
    U* out=reinterpret_cast<U*>(panel_data);
    for (int i=0;i<bytes/4;i+=8) {
        U a=in[i], b=in[i+1], c=in[i+2], d=in[i+3];
        U e=in[i+4], f=in[i+5], g=in[i+6], h=in[i+7];
        out[i]=a; out[i+1]=b; out[i+2]=c; out[i+3]=d;
        out[i+4]=e; out[i+5]=f; out[i+6]=g; out[i+7]=h;
    }
    return panel_data;
}

// Single-way projection with two *separate* rounded products. At most
// 160 signed byte products give |dot| <= 2,621,440. For a row scale
// below 65536 the first multiply-high computes floor(dot*scale/128)
// and the rounded Q8 intermediate fits with one extra bit. The 36-tap
// basis has room for three extra bits, supporting 20-bit weight scales.
template<int Extra>
static inline void finish_single(I* __restrict out,int n,const I* bias,const I* weight,
                                 const I* dot,U scale) {
    const U factor=scale<<16;
    #pragma GCC unroll 2
    for(int j=0;j<n;++j) {
        /* 原为 RV32 的 mulhsu；S3 上走 q8base.h 的逐位等价实现。 */
        const I half=mulhsu32(I(U(dot[j])<<9),factor);
        const I t=(half+1)>>1;
        const I high=mulhsu32(I((U(t)<<Extra)),U(weight[j])<<(15-Extra));
        out[j]=bias[j]+((high+1)>>1);
    }
}
