        const int lo=imax(0,-k),hi=imin(nw,n-k);
        auto row=[&](int pos){
            return (pos<0||pos>=n?aw.zero:aw.norm[off+pos%span]).view();
        };
        if(lo==0 && hi==4){
            View left[4],center[4],right[4],sr[4];
            for(int u=0;u<4;u++){
                int p=k+u;
                left[u]=row(p-g);center[u]=row(p);right[u]=row(p+g);
                sr[u]=aw.skip[skipoff+p%skipspan].view();
            }
            aw.residual4(block,left,center,right,sr,0);
        }else for(int u=lo;u<hi;){
            const int p=k+u;
            if(u+1<hi){
                aw.batch_residual24(block,row(p-g),row(p),row(p+g),
                    row(p+1-g),row(p+1),row(p+1+g),aw.skip[skipoff+p%skipspan],aw.skip[skipoff+(p+1)%skipspan],
                    item[u],item[u+1]);
                u+=2;
            }else{
                block.up.triple(vec,row(p-g),row(p),row(p+g));
                silu24(vec,160);
                aw.work->temp.pack(vec,160);
                block.down.apply(vec,aw.work->temp.view());
                accum24(vec,aw.skip[skipoff+p%skipspan].view(),144);
                item[u].pack(vec,144);
                ++u;
            }
        }
