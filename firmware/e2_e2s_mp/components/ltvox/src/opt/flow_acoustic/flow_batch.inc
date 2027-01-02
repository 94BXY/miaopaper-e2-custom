// S3：ch8_voc_buf 只放 FlowHead（3,120 B）。RenderTables（damp/win/pulse）
// 不再拷进 RAM —— v25 的声码器同样直接读 flash 里的表，数值与速度不变。
static_assert(sizeof(FlowHead)<=3120,"ch8_voc_buf too small");
void flow_keep_head(int tm,int nw){
    const int start=tm-10;
    const int rows=imin(nw,aw.total-start)-imax(0,-start);
    auto& src=Wide::active();
    stage.head=new(ch8_voc_buf) FlowHead;
    for(int i=0;i<rows;++i)
        for(int j=0;j<39;++j)stage.head->y[i][j]=src.y[i][j];
}
__attribute__((noinline)) bool flow_emit(bool last){
    const int n=stage.count-int(!last);
    if(n<=0 || n>VocScratch::WIDE_ROWS)return false;
    const int before=vs.time;
    const int64_t start=esp_timer_get_time();
    ch8_flow_stage(0,n);
    auto& scratch=*new(shared) VocScratch;
    Frame* f=stage.bank->f;
    bool ok=scratch.run_flow(v,vs,f,n,last,write,user);
    acoustic_phase();
    ch8_flow_stage(1,n);
    stage.vocoder+=esp_timer_get_time()-start;
    if(!ok || vs.time!=before+n)return false;
    if(!last){
        f[0]=f[n];
        f[1]=f[n+1];
    }
    stage.count=int(!last);
    if(last || vs.time>=16)stage.primed=true;
    return true;
}
bool flow_feed(const Frame& f){
    if(stage.count>VocScratch::WIDE_ROWS)return false;
    stage.bank->f[++stage.count]=f;
    // Split the initial 16 frames once. Subsequent 32-frame batches
    // reach the same prefill boundaries as a single 16-frame startup.
    int target=VocScratch::WIDE_ROWS;
    if(!stage.primed)target=vs.time?16-vs.time:CH8_FLOW_FIRST_VOC;
    // A costly encoder at a later P8 boundary may starve the consumer.
    // Return four frames early and keep the next full batch aligned.
    else if(stage.boundary && vs.time<VocScratch::WIDE_ROWS)
        target=vs.time?VocScratch::WIDE_ROWS-vs.time:4;
    return stage.count<=target || flow_emit(false);
}
