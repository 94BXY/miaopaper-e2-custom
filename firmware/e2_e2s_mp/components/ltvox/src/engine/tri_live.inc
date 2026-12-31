// Only a switch requested during synthesis uses this path. The normal
// one-pass projection overwrites P8 records with smaller Encoded rows.
// Recreate those records from the exact already-normalized source bytes
// between decoder tiles. This never touches the PCM ring or FlowBank.
const void* live_acoustic;
uint8_t* live_storage;
int live_index,live_style;
bool live_staged;

unsigned live_request()const{
    if(!live.text || !ch8_voice_pending)return 0;
    const unsigned id=ch8_voice_pending();
    if(!id || id>sizeof(voices)/sizeof(voices[0]))return 0;
    if(selected!=&voices[id-1])return id;
    live.notify(id,accepted);
    return 0;
}

__attribute__((noinline)) bool live_reproject(bool in_span){
    static_assert(CH8_PLAN_MAX%8==0);
    static_assert(CH8_PLAN_MAX+PHONES*sizeof(Timeline)<=C3_FLOW_SCRATCH);
    // The front end and saved timelines do not coexist. Only the front
    // end uses the tail of this arena while reading the lexicon.
    auto* plan=ch8_wide_buf;
    auto* temp=plan+CH8_PLAN_MAX;
    const int bytes=ch8_text_plan(live.lex,live.lex_bytes,live.text,live.length,live_style,
                                  temp,size_t(C3_FLOW_SCRATCH)-CH8_PLAN_MAX,plan,CH8_PLAN_MAX,nullptr);
    if(bytes<=0)return false;
    Reader r(plan,size_t(bytes),"CH8P0001");
    if(r.integer()!=live_style)return false;
    const int parts=r.integer();
    if(parts<=live_index || parts>CH8_TEXT_PARTS)return false;
    int used=0;
    // A staged plan has already projected every following language span
    // with the old voice. Refresh those rows too. In the short-plan path
    // subsequent spans still have their original P8 bytes available.
    for(int i=0;i<parts;++i){
        Part p;
        if(!p.read(r,used))return false;
        used+=p.n;
        const Phone* rows=r.take<Phone>(p.n);
        if(!r.ok)return false;
        if(i<live_index)continue;
        const Part& orig=directory[live_staged?i:0];
        if(p.n!=orig.n || p.lang!=orig.lang || (live_staged&&p.offset!=orig.offset))return false;
        if(!aw.select(a,live_style,p.lang,p.n,live_storage+orig.offset*sizeof(Encoded)))return false;
        const bool preserve=in_span && i==live_index;
        if(preserve)for(int k=0;k<p.n;++k)
            __builtin_memcpy(temp+k*sizeof(Timeline),&aw.seq[k].time,sizeof(Timeline));
        if(!aw.project(rows,true))return false;
        if(preserve)for(int k=0;k<p.n;++k)
            __builtin_memcpy(&aw.seq[k].time,temp+k*sizeof(Timeline),sizeof(Timeline));
        if(!live_staged)break;
    }
    if(in_span){
        const Part& p=directory[live_staged?live_index:0];
        if(!aw.select(a,live_style,p.lang,p.n,live_storage+p.offset*sizeof(Encoded)))return false;
        // The text cursor and durations belong to the old timeline.
        // Recompute only the acoustic states, not a new schedule.
        aw.encode();
    }
    return true;
}

bool live_switch(unsigned id,bool in_span){
    const VoiceTable& next=voices[id-1];
    if(!a.load(live_acoustic,867820,next.data,next.magic))return false;
    if((in_span||live_staged)&&!live_reproject(in_span))return false;
    selected=&next;
    live.notify(id,accepted);
    return true;
}
