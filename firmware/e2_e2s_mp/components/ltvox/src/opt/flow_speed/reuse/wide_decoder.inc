// Advance a complete tile through each decoder layer. aw.norm and aw.skip
// retain only the 2*g previous normalized contexts and g previous skip rows.
// In each layer k is the absolute input timestep of slot zero in this window.
// Compute per-frame relative features once, then visit projection panels
// in model order. The cached token product is panel-local and survives
// temporal block boundaries. Paired inputs use the original integer kernel.
#ifdef CH8_DBG_DUMP
/* 测试台专用：把解码链各阶段的行按顺序写进 ch8_dd 前 17 个槽位的扁平池，
 * 每条记录 40 个 int（scale, sum, 36 个打包字节），由 main.c 统一打印。 */
static void dd_row(const Row<144>* item,int idx,int tag,int row){
    int cur=ch8_dd_cur;
    if(cur+40>17*200)return;
    int32_t* o=&ch8_dd[0][0]+cur;
    o[0]=tag;o[1]=row;
    o[2]=item[idx].scale;o[3]=item[idx].sum;
    for(int j=0;j<36;++j){
        U w=0;
        for(int t=0;t<4;++t)w|=(U)(uint8_t)item[idx].x[4*j+t]<<(8*t);
        o[4+j]=(I)w;
    }
    ch8_dd_cur=cur+40;
}
/* item[i] 对应绝对帧号 k+i；只导出 [r0,r1] 且落在 [lo,hi) 内的行。 */
static void dd_range(const Row<144>* item,int k,int lo,int hi,int r0,int r1,int tag){
    for(int r=r0;r<=r1;++r){
        const int i=r-k;
        if(i<lo||i>=hi)continue;
        dd_row(item,i,tag,r);
    }
}
#endif
void wide_relative(int tm,int& phone,int nw,int origin,Wide& s){
    const auto& m=*aw.net;
    const auto& p=m.proj;
    const int count=imin(nw,aw.total-tm);
    if(count<=0)return;
    ch8_preload(p.w,p.n*imin(PANEL,p.o));
    const int first=phone;
    auto* hidden=s.start_hidden();
    auto* item=s.slots+4;
    int ids[Wide::W];
    for(int i=0;i<count;++i){
        const int k=tm+i;
        while(phone+1<aw.count && aw.seq[phone+1].time.start<=k+origin)++phone;
        ids[i]=phone;
        aw.relative(phone,k+origin,aw.work->vec);
        hidden[i].pack(aw.work->vec,24);
    }
    for(int j=0;j<p.o;j+=PANEL){
        const int width=imin(PANEL,p.o-j);
        const B* w=p.w+j*p.n;
#ifdef CH8_C3_PANEL_CACHE
        w=cache_panel(w,p.n*width);
        if(j+width<p.o)ch8_preload(p.w+(j+width)*p.n,p.n*imin(PANEL,p.o-j-width));
#endif
        I* cached=aw.cached+j;
        int prev=first;
        for(int u=0;u<count;u+=2){
            I z[2][PANEL];
            if(u+1<count)
                dotpair24(z[0],z[1],hidden[u].x,hidden[u+1].x,w+width*m.width,24,width);
            else
                dotpanel(z[0],hidden[u].x,w+width*m.width,24,width);
            const int end=imin(2,count-u);
            for(int a=0;a<end;++a){
                const int i=u+a;
                const auto st=aw.seq[ids[i]].state.view();
                if(ids[i]!=prev || !(tm+i))dotpanel(cached,st.x,w,m.width,width);
                prev=ids[i];
                batch_finish24<2>(s.y[i]+j,width,p.bias+j,p.scale+j,cached,z[a],nullptr,
                                  st.scale,hidden[i].scale,0);
            }
        }
    }
    for(int i=0;i<count;++i)item[i].pack(s.y[i],144);
#ifdef CH8_DBG_DUMP
    if(aw.en && tm==40) dd_range(item,tm,0,count,38,58,0);        /* proj 输出（item） */
#endif
}

void wide_step(int tm,int& phone,int nw,int origin){
    ch8_service();
#ifdef CH8_DBG_DUMP
    {
        int c=ch8_dd[26][0]++;
        if(c<39){
            ch8_dd[26][1+5*c]=tm; ch8_dd[26][2+5*c]=nw;
            ch8_dd[26][3+5*c]=origin; ch8_dd[26][4+5*c]=aw.total;
            ch8_dd[26][5+5*c]=aw.en?1:0;
        }
    }
#endif
    auto& s=Wide::acquire();
    const auto& m=*aw.net;
    const int n=aw.total;
    wide_relative(tm,phone,nw,origin,s);
    auto* item=s.slots+4;
    int k=tm,off=0;
    for(int b=0;b<m.blocks;++b){
        const auto& block=m.dec[b];
        const int g=block.gap;
        auto* skip=s.slots+(4-g);
        auto* norm=s.start_norm();
        for(int u=0;u<g;++u)skip[u]=tm?aw.skip[off+u]:aw.zero;
        for(int u=0;u<2*g;++u)norm[u]=tm?aw.norm[2*off+u]:aw.zero;
#if defined(CH8_C3_NORM) && defined(CH8_C3_STAGED)
        const bool fast=WidePost::prepare(block.norm,s.y[0]);
#endif
        for(int u=0;u<nw;++u){
            if(k+u>=0 && k+u<n){
#if defined(CH8_C3_NORM) && defined(CH8_C3_STAGED)
                if(fast && U(item[u].scale)<=ONE && !item[u].z)
                    WidePost::norm(block.norm.beta,s.y[0],item[u],norm[2*g+u],s.y[1]);
                else
#endif
                    aw.normalize(block.norm,item[u],norm[2*g+u]);
            }else{
                skip[g+u]=aw.zero;
                norm[2*g+u]=aw.zero;
            }
        }
        // Both histories must survive the in-place output and scratch reuse.
        for(int u=0;u<g;++u)aw.skip[off+u]=skip[nw+u];
        for(int u=0;u<2*g;++u)aw.norm[2*off+u]=norm[nw+u];
        k-=g;
        const int lo=imax(0,-k),hi=imin(nw,n-k);
        if(lo<hi){
            s.residual(block,hi-lo,lo);
            for(int u=hi-1;u>=lo;--u){
#if defined(CH8_C3_NORM) && defined(CH8_C3_STAGED)
                WidePost::add(item[u],s.y[u-lo],144,skip[u].view());
#else
                batch_add24(s.y[u-lo],skip[u].view(),144);
                item[u].pack(s.y[u-lo],144);
#endif
            }
        }
        off+=g;
#ifdef CH8_DBG_DUMP
        if(aw.en && tm==40){
            static const int r0[5]={39,41,45,47,48},r1[5]={57,55,51,49,48};
            dd_range(item,k,lo,hi,r0[b],r1[b],1+b);
        }
#endif
    }
    // Compute the head in bulk, then commit individual raw frames to the
    // existing prosody ring in their original order.
    const int lo=imax(0,-k),hi=imin(nw,n-k);
    if(lo<hi){
        auto* norm=s.start_norm();
#if defined(CH8_C3_NORM) && defined(CH8_C3_STAGED)
        const bool fast=WidePost::prepare(m.decnorm,s.y[0]);
#endif
        for(int u=lo;u<hi;++u){
#if defined(CH8_C3_NORM) && defined(CH8_C3_STAGED)
            if(fast && U(item[u].scale)<=ONE && !item[u].z)
                WidePost::norm(m.decnorm.beta,s.y[0],item[u],norm[u-lo],s.y[1]);
            else
#endif
                aw.normalize(m.decnorm,item[u],norm[u-lo]);
            s.inputs[0][u-lo]=norm[u-lo].view();
        }
        s.affine<1>(m.head,hi-lo);
#ifdef CH8_DBG_DUMP
        for(int r=46;r<=50;++r){
            const int u=r-(k+lo);
            if(u<0||u>=hi-lo)continue;
            int32_t* o=ch8_dd[17]+(r-46)*40;
            for(int j=0;j<39;++j)o[j]=(I)s.y[u][j];
        }
#endif
    }
}
