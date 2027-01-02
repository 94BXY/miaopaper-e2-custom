// One producer; the shared arenas are not reentrant. Exactly one frame
// before the next batch and one frame of look-ahead survive a normal emit.
struct FlowBank {
    Frame f[VocScratch::WIDE_ROWS+2];
    static void* operator new(size_t,void* p)noexcept{return p;}
};
struct FlowHead {
    I y[Wide::W][39];
    static void* operator new(size_t,void* p)noexcept{return p;}
};
// acoustic_phase() uses the very end of the transient region. Projection
// and live re-encoding must not touch that tail while it is in use.
static_assert(sizeof(Wide)+sizeof(AcousticTemp)<=C3_FLOW_SCRATCH);
#if CH8_TRI_LIVE
/* 仅实时换声（tri_live）把 Timeline 副本放进暂存区；S3 未启用。 */
static_assert(CH8_PLAN_MAX+PHONES*sizeof(Timeline)+sizeof(AcousticTemp)<=C3_FLOW_SCRATCH);
#endif
#ifdef CH8_VOC_WIDE
static_assert(sizeof(VocScratch::Wide)<=C3_VOC_OFFSET);
static_assert(alignof(Wide)<=8 && alignof(VocScratch::Wide)<=8);
#else
static_assert(alignof(Wide)<=8);
#endif
static_assert(C3_VOC_OFFSET%16==0 && C3_VOC_OFFSET+sizeof(VocScratch)<=C3_FLOW_SCRATCH);
static_assert(C3_FLOW_SCRATCH-sizeof(VocScratch)>=C3_VOC_OFFSET);
static_assert(C3_FLOW_SCRATCH+sizeof(FlowBank)<=C3_WIDE_BYTES);
static_assert(C3_FLOW_SCRATCH%16==0 && C3_WORK_OFFSET%16==0);
static_assert(VocScratch::WIDE_ROWS==32);
struct Stage {
    FlowBank* bank;
    FlowHead* head;
    int count;
    bool primed,boundary;
    int64_t started,vocoder;
};
static Stage stage;
