#ifndef CH8_FLOW_SMOOTH
#define CH8_FLOW_SMOOTH 0
#endif
// The decoder keeps 16 feature rows and two mirrored copies of the
// scalar pitch/gain envelopes, so smoothing crosses the ring boundary.
static int slot(int t){return t&15;}
void norm_duplicate(int pos) {
    const int center=pos+7;
    const int twin=center<16?center+16:center-16;
    aw.stress[twin]=aw.stress[center];
    aw.gain[twin]=aw.gain[center];
}
void shaped(int t,I high){
    int i=slot(t),center=i+7;
    aw.shape(i,imax(0,center-t),imin(32,center+aw.total-t),high);
}
I channel(int t,int j)const {
    int i=slot(t);
    I x=aw.v[i][j];
    if(aw.en && j>=3 && j<25 && aw.seq[aw.ids[i]].id>=4){
        I u=aw.v[slot(imax(0,t-3))][j],w=aw.v[slot(imin(aw.total-1,t+3))][j];
        x+=mul(aw.english->emphasis,clip(x-(u+w)/2,-ONE,ONE));
    }
    return x;
}
void close_frame(int t,I high,Frame& dest,int origin){
    const int i=slot(t);
    I* x=aw.work->frame;
    for(int j=0;j<38;++j)x[j]=channel(t,j);
    x[38]=aw.v[i][38];
    if(!aw.en) {
        // Mandarin derivatives see the unshaped control row. Apply the
        // envelope to the output copy and restore the ring afterwards.
        const I a=aw.v[i][0],b=aw.v[i][2],c=aw.v[i][38];
        shaped(t,high);
        x[0]=aw.v[i][0];x[2]=aw.v[i][2];x[38]=aw.v[i][38];
        aw.v[i][0]=a;aw.v[i][2]=b;aw.v[i][38]=c;
    }
    aw.finish(i,t+origin,dest);
}
// The normalized ring covers both neighbors. The unnormalized skip
// only needs the current center, so it can expire g steps earlier.
void project_relative(int tm,int& phone,int nw,int origin,Row<144>* item){
    const ModelPart& m=*aw.net;
    const int n=aw.total;
    I* vec=aw.work->vec;
    for(int u=0;u<nw&&tm+u<n;u++){
        int k=tm+u;
        auto& x=item[u];
        const int prev_phone=phone;
        while(phone+1<aw.count && aw.seq[phone+1].time.start<=k+origin)++phone;
        aw.relative(phone,k+origin,vec);
        aw.work->temp.pack(vec,24);
        // Only the final 24 relative-position features vary during a phone.
        // Cache the remaining projection before rounding.
        const auto& p=m.proj;
        const auto st=aw.seq[phone].state.view(),rel=aw.work->temp.view();
        I y[PANEL];
        for(int j=0;j<p.o;j+=PANEL){
            const int width=imin(PANEL,p.o-j);
            const auto w=p.w+j*p.n;
            I* cached=aw.cached+j;
            if(phone!=prev_phone||!k)dotpanel(cached,st.x,w,m.width,width);
            dotpanel(y,rel.x,w+width*m.width,24,width);
            batch_finish24<2>(vec+j,width,p.bias+j,p.scale+j,cached,y,nullptr,st.scale,rel.scale,0);
        }
        x.pack(vec,144);
    }
}
#ifdef CH8_C3_WIDE
#include "wide_decoder.inc"
#else
void batch_step24(int tm,int& phone,int nw,int origin){
    const ModelPart& m=*aw.net;
    const int n=aw.total;
    Row<144>* item=aw.item;
    I* vec=aw.work->vec;
    {
        const int64_t t_pr=esp_timer_get_time();
        project_relative(tm,phone,nw,origin,item);
        ch8_us_pr+=esp_timer_get_time()-t_pr;
    }
    const int64_t t_blk=esp_timer_get_time();
    int off=0,skipoff=0,k=tm;
    for(int b=0;b<m.blocks;++b){
        const auto& block=m.dec[b];
#ifdef CH8_C3_TILES
        const int g=block.gap, span=2*g+4,skipspan=g+4;
#else
        const int g=block.gap, span=2*g+2,skipspan=g+2;
#endif
        {
            const int64_t t_nrm=esp_timer_get_time();
            for(int u=0;u<nw;++u){
                const int pos=k+u;
                if(pos>=0&&pos<n){
                    const int s=off+pos%span;
                    aw.skip[skipoff+pos%skipspan]=item[u];
                    aw.normalize(block.norm,item[u],aw.norm[s]);
                }
            }
            ch8_us_nrm+=esp_timer_get_time()-t_nrm;
        }
        k-=g;
#ifdef CH8_C3_TILES
        #include "tile_decoder.inc"
#else
        if(nw==2&&k>=0&&k+1<n){
            const int c0=off+k%span,c1=off+(k+1)%span;
            auto left=[&](int pos){return (pos>=g?aw.norm[off+(pos-g)%span]:aw.zero).view();};
            auto right=[&](int pos){return (pos+g<n?aw.norm[off+(pos+g)%span]:aw.zero).view();};
            aw.batch_residual24(block,left(k),aw.norm[c0].view(),right(k),
                left(k+1),aw.norm[c1].view(),right(k+1),aw.skip[skipoff+k%skipspan],aw.skip[skipoff+(k+1)%skipspan],item[0],item[1]);
        } else if(k<n&&k+nw>0) {
            const int u=k<0?1:0;
            const int pos=k+u;
            auto& l=pos>=g?aw.norm[off+(pos-g)%span]:aw.zero;
            auto& r=pos+g<n?aw.norm[off+(pos+g)%span]:aw.zero;
            int c=off+pos%span;
            block.up.triple(vec,l.view(),aw.norm[c].view(),r.view());
            silu24(vec,160);
            aw.work->temp.pack(vec,160);
            block.down.apply(vec,aw.work->temp.view());
            accum24(vec,aw.skip[skipoff+pos%skipspan].view(),144);
            item[u].pack(vec,144);
        }
#endif
        off+=span;skipoff+=skipspan;
    }
    ch8_us_blk+=esp_timer_get_time()-t_blk;
}
#endif
void batch_commit24(int tm,int u,int& postphone,I pitch,I clarity,int origin,int batch){
#if !defined(CH8_C3_TILES) || defined(CH8_C3_WIDE)
    (void)batch;
#endif
    const int n=aw.total;
    int k=tm-10;
    I* vec=aw.work->vec;
    if(k>=0&&k<n){
#ifdef CH8_C3_WIDE
        const int ihead=u-imax(0,u-k);
#ifdef CH8_C3_FLOW
        for(int j=0;j<39;++j)vec[j]=stage.head->y[ihead][j];
#else
        for(int j=0;j<39;++j)vec[j]=Wide::active().y[ihead][j];
#endif
#else
        const ModelPart& m=*aw.net;
        auto& x=aw.item[u];
        auto& y=aw.norm[sizeof(aw.norm)/sizeof(aw.norm[0])-1];
#ifdef CH8_C3_TILES
        // Keep all four head projections outside the shared vocoder area.
        // Commit exactly one spectrum at a time to preserve decoder scheduling.
        if(batch==4 && k-u>=0 && k-u+4<=n){
            if(u==0){
                View heads[4];
                for(int r=0;r<4;++r){
                    aw.normalize(m.decnorm,aw.item[r],aw.qtemp[r]);
                    heads[r]=aw.qtemp[r].view();
                }
                affine4<1>(m.head,aw.quad,heads);
            }
            for(int j=0;j<39;++j)vec[j]=aw.quad[u][j];
        }else
#endif
        {
            aw.normalize(m.decnorm,x,y);
            m.head.apply(vec,y.view());
        }
#endif
        while(postphone+1<aw.count&&aw.seq[postphone+1].time.start<=k+origin)++postphone;
        const int i=slot(k);
        aw.ids[i]=postphone;
        const auto& tt=aw.seq[postphone].time;
        I position=ratio(2*(k+origin-tt.left)+1,2*tt.width);
        aw.standard(i,k+origin,pitch,clarity,position);
        norm_duplicate(i);
    }
}
// Defer unconfirmed trailing silence. If it turns into an internal
// pause too long for the cache, regenerate only the missing window
// and continue with the same ring. Each frame is delivered once.
bool ring_segment(int left,int right,Frame* carry,int hold){
    const bool trim=left>=0&&right>=0;
    I high=divq(lnq(aw.en?336_q:317_q)-4.95309067_q,0.32925287_q);
    // Mandarin: 10 convolution + 5 prosody.
    // English:   8 convolution + 5 prosody + 2 derivative.
    const int delay=aw.en?17:15;
    const int frames=aw.total;
#if CH8_FLOW_SMOOTH && defined(CH8_C3_FLOW)
    const int prior_time=vs.time;
#endif
    int origin=0,next=0,last=-1,confirmed=-1;
#if CH8_TRI_LIVE
    constexpr int fade=3;
    Frame previous[fade];
    int blended=fade;
#endif
    for(;;){
        const auto& c=*aw.cfg;const auto& opt=*aw.english;
        I rate=aw.en?mul(divq(c.pitch,1.026_q),opt.pitch_center):c.pitch;
        I pitch=divq(lnq(rate),0.32925287_q);
        I clarity=aw.en?mul(divq(c.clarity,1.12_q),opt.detail):c.clarity;
#if CH8_TRI_LIVE
        unsigned change=0;
#endif
        // Ring indices and convolution bounds are local to the current
        // window. Timelines, cadence, trimming and delivery use absolute
        // positions in the original language span.
        aw.total=frames-origin;
        int ahead=0,current=0,phone=0,postphone=0;
        bool restart=false;
        for(int t=0;t<aw.total+delay;++t){
#ifdef CH8_COUNT
            ch8_count_stage(1,t>=delay,t<aw.total,0);
#endif
            if(!ahead){
#ifdef CH8_C3_WIDE
                int nw=imin(Wide::W,aw.total+delay-t);
#ifdef CH8_C3_FLOW
#if CH8_FLOW_SMOOTH
                // The first tile after a language transition usually
                // confirms a pause. Publish it before another full tile.
                if(prior_time && !origin && stage.primed && vs.time==prior_time){
                    if(t && stage.count>1 && !flow_emit(false))return false;
                    if(!t)nw=imin(nw,delay+aw.seq[0].time.d+4);
                }
#endif
#if CH8_TRI_LIVE
                // A pending tail may still become a pause. Do not switch
                // during a replay, before delivery, or inside that tail.
                if(t>=delay && origin+t-delay==next && next && blended==fade && nw>=fade &&
                   (!ch8_voice_can_switch || ch8_voice_can_switch(aw.count))){
                    change=live_request();
                    if(change)nw=fade;
                }
#endif
                if(!t && !origin && !accepted)
                    stage.boundary=stage.primed && (CH8_FLOW_SMOOTH || aw.count>=30);
                if((!stage.primed || stage.boundary) && !t && !origin && !accepted){
#if CH8_FLOW_SMOOTH
                    // Mixed text removes leading silence. Budget through
                    // the initial phone plus three frames for the onset
                    // detector. This is only a scheduling hint: keep all
                    // original trimming and the full receptive field.
                    const int first=(stage.primed?4:CH8_FLOW_FIRST_VOC)+1;
                    const int onset=trim?aw.seq[0].time.d+3:0;
                    nw=imin(nw,delay+imax(first,onset));
#else
                    // Leave enough context for the 15-frame delay and
                    // one frame of vocoder lookahead. Mixed spans also
                    // trim leading silence. Do not add a decoder pass.
                    const int first=delay+CH8_FLOW_FIRST_VOC+1+(trim?8:0);
                    const int rem=(aw.total+delay-1)%Wide::W+1;
                    nw=imin(nw,(imax(first,rem)+3)&~3);
#endif
                }
#if CH8_FLOW_SMOOTH
                else if(!stage.primed && !origin && t){
                    const int left=16-vs.time+1-stage.count;
                    nw=imin(nw,imax(8,(left+3)&~3));
                }
                // Limit the initial bursts, then recover the normal
                // 40-frame cadence at the third tile boundary. A three-
                // frame live fade and its warm-up must never be split.
                else if(!origin && t && t<120 && nw>=8){
                    const int target=120-t;
                    nw=imin(nw,target<8?32:imin(32,target));
                }
#endif
#endif
                wide_step(t,phone,nw,origin);
#ifdef CH8_C3_FLOW
                flow_keep_head(t,nw);
#endif
#else
                int nw=(t+1>=aw.total+delay || (t>=delay&&(!vs.time||(t&1))))?1:2;
#ifdef CH8_C3_TILES
                if(t+4<=aw.total+delay && (t<delay||vs.time>=2))nw=4;
#endif
                {
                    if(nw>=1&&nw<5)++ch8_nw[nw];
                    const int64_t t_enc=esp_timer_get_time();
                    batch_step24(t,phone,nw,origin);
                    ch8_us_ac+=esp_timer_get_time()-t_enc;
                }
#endif
                ahead=nw;current=0;
            }
            batch_commit24(t,current,postphone,pitch,clarity,origin,current+ahead);
            ++current;--ahead;
            int k=t-delay;
            if(aw.en && k+2>=0 && k+2<aw.total)shaped(k+2,high);
            if(k<0)continue;
            const int pos=k+origin;
            if(pos<next)continue; // warm-up, audio already emitted
            Frame& f=carry[pos&(hold-1)];
            close_frame(k,high,f,origin);
#if CH8_TRI_LIVE
            if(change){
                // Calculate the first three not-yet-delivered frames in
                // the old voice too. Nothing is emitted until after the
                // new speaker has warmed up at the same timeline offset.
                previous[current-1]=f;
                if(ahead)continue;
                if(!live_switch(change,true))return false;
                origin=imax(0,next-delay);
                blended=0;restart=true;break;
            }
            if(blended<fade){
                const Frame& prior=previous[blended];
                const int w=++blended;
                for(int j=0;j<39;++j)
                    f.v[j]=H(divround((fade+1-w)*int(prior.v[j])+w*int(f.v[j]),fade+1));
            }
#endif
            if(!trim || pos<=confirmed){
                if(!output(f))return false;
                ++next;
                continue;
            }
            if(AcousticWork::active(f)){
                if(last<0)next=imax(0,pos-left);
                last=pos;
            }
            if(last<0)continue;
            const int finish=imin(pos+1,last+right+1);
            if(next<finish && pos-next>=hold){
                // A later active frame confirms the missing run. Rewind
                // only the acoustic ring to the first missing frame minus
                // its full receptive field. No vocoder or FIFO reset.
                confirmed=pos;
                origin=imax(0,next-delay);
                restart=true;
                break;
            }
            while(next<finish){
                if(!output(carry[next&(hold-1)]))return false;
                ++next;
            }
        }
        if(!restart){
            if(!trim || last>=0 || confirmed>=0){aw.total=frames;return true;}
            // No active frame in the entire span. Preserve it untrimmed.
            origin=0;
            confirmed=frames-1;
        }
#ifdef CH8_REPLAY_COUNTER
        ++ch8_replays;
#endif
    }
}
