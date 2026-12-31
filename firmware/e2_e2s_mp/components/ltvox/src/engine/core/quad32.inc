// Four consecutive time positions reuse each panel. QuadPlan implementations
// share this ABI. Each output row has PANEL entries, including tail panels.
#if !defined(CH8_C3_PACK)
#if defined(CH8_S3_PIE)
/* C3 的 P16Plan 是一张预计算的“两行打包乘”边界表，配套 mac32.S 的汇编。
 * S3 上不启用那条路径，这里给一个空壳，好让 Wide/Flow 的调用签名保持不变
 * （prep 是空操作，plan 数组只剩下占位作用）。 */
template<int Max> struct P16Plan {
    void prep(const B*,const B*,int){}
};
#endif
template<int Max> struct QuadPlan {
    void prep(const View* rows,int k){
        (void)rows;(void)k;
    }
    void run(I* out,const View* rows,const B* w,int k,int n)const{
#if defined(CH8_DBG_KERNEL)
        {
            I sv[4][PANEL];
            for(int r=0;r<4;++r)
                for(int j=0;j<n&&j<PANEL;++j)sv[r][j]=kdot(rows[r].x,w+(size_t)j*k,k);
            for(int r=0;r<4;++r)
                for(int j=0;j<n&&j<PANEL;++j)out[r*PANEL+j]=sv[r][j];
            if(!ch8_force_c){
                I pv[4][PANEL];
                pie8_dotquad(&pv[0][0],PANEL,rows[0].x,rows[1].x,rows[2].x,rows[3].x,w,k,n);
                for(int r=0;r<4;++r)
                    for(int j=0;j<n&&j<PANEL;++j)
                        if(pv[r][j]!=sv[r][j]){
                            krec(3,k,n,r*PANEL+j,pv[r][j],sv[r][j],rows[r].x,w+(size_t)j*k);
                            r=4;break;
                        }
            }
            return;
        }
#endif
#if defined(CH8_S3_PIE)
        /* 4 帧共用一遍权重：每行从 flash 只读一次到 RAM，再算 4 个点积。
         * ch8_force_c 是测试台的运行时开关（默认 0，固件里恒走 PIE）。 */
        if(!ch8_force_c){
            pie8_dotquad(out, PANEL, rows[0].x, rows[1].x, rows[2].x, rows[3].x, w, k, n);
            return;
        }
#endif
        for(int i=0;i<2;++i){
            I* a=out+2*i*PANEL;
            dotpair24(a,a+PANEL,rows[2*i].x,rows[2*i+1].x,w,k,n);
        }
    }
#if defined(CH8_S3_PIE)
    /* Wide 路径逐块调用的入口：只处理前 count 行（count 可小于 4，
     * 多出来的行是上一行的副本，调用方不会提交它们的结果）。 */
    static void run_rows_view(const P16Plan<Max>* p,I* out,const View* rows,
                              const B* w,int k,int n,int count){
        (void)p;
        if(count>=3){
            pie8_dotquad(out, PANEL, rows[0].x, rows[1].x, rows[2].x, rows[3].x, w, k, n);
            return;
        }
        if(count==2){
            dotpair24(out,out+PANEL,rows[0].x,rows[1].x,w,k,n);
            return;
        }
        dotpanel(out,rows[0].x,w,k,n);
    }
    void run_rows(I* out,const View* rows,const B* w,int k,int n,int count)const{
        run_rows_view(nullptr,out,rows,w,k,n,count);
    }
#endif
};
#endif
template<int Ways,size_t OutN> static __attribute__((noinline))
void affine4(const Affine& m,I (&dst)[4][OutN],const View* a,const View* b=nullptr,const View* c=nullptr){
    const int k=m.n/Ways;
    QuadPlan<160> plans[Ways];
    I tmp[Ways][4*PANEL];
    plans[0].prep(a,k);
    if constexpr(Ways==3){plans[1].prep(b,k);plans[2].prep(c,k);}
    for(int j=0;j<m.o;j+=PANEL){
        auto w=m.w+j*m.n;
        int n=imin(PANEL,m.o-j);
        const long long t_dot=esp_timer_get_time();
        plans[0].run(tmp[0],a,w,k,n);
        if constexpr(Ways==3){
            plans[1].run(tmp[1],b,w+k*n,k,n);
            plans[2].run(tmp[2],c,w+2*k*n,k,n);
        }
        ch8_us_dot+=esp_timer_get_time()-t_dot;
        for(int i=0;i<4;++i){
            int z=i*PANEL;
            if constexpr(Ways==3)
                batch_finish24<3>(dst[i]+j,n,m.bias+j,m.scale+j,tmp[0]+z,tmp[1]+z,tmp[2]+z,
                                   a[i].scale,b[i].scale,c[i].scale);
            else
                batch_finish24<1>(dst[i]+j,n,m.bias+j,m.scale+j,tmp[0]+z,nullptr,nullptr,a[i].scale,0,0);
        }
    }
}
