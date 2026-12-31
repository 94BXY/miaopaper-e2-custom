    I quad[4][160];
    Row<160> qtemp[4];
#ifndef CH8_C3_WIDE
    void residual4(const Residual& m,const View* l,const View* c,const View* r,const View* skiprow,int first){
        View in[4];
        affine4<3>(m.up,quad,l,c,r);
        for(int i=0;i<4;++i){
            batch_silu24(quad[i],m.up.o);qtemp[i].pack(quad[i],m.up.o);
            in[i]=qtemp[i].view();
        }
        affine4<1>(m.down,quad,in);
        for(int i=0;i<4;++i){
            batch_add24(quad[i],skiprow[i],144);
            item[first+i].pack(quad[i],144);
        }
    }
#endif
