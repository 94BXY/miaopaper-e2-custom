// Use two passes over pypinyin and local longest-match overrides.
// Tone sandhi follows user entries. A suffix "儿" binds to its previous vowel.
inline int ztone(U v){return (v>>12)&7;}
inline U tone(U v,int t){return U((v&0x8fff)|(t<<12));}
static void zhmark(H* a,int p){if(p>0&&p<=5)a[84+p]=Q;}
static int zstop(C x){
    if(x=='?')return 1;
    if(x=='!')return 2;
    if(x==u'。'||x=='.')return 3;
    if(x==';'||x==':'||x==u'、')return 5;
    return 4;
}
bool Front::readzh(const C* s,int n,int mark){
    if(n<=0||n>COUNT){b.err=-4;return false;}
    U* p=z.py;B* known=z.covered;
    memset(known,0,n);
    for(int i=0;i<n;i++)p[i]=le16(dict.base+(s[i]-0x4e00)*2);
    dict.patch(s,n,p,dict.phr,5);
    dict.patch(s,n,p,dict.lex,8,known);
    for(int i=0;i<n;i++){
        const C c=s[i],t=(i<n-1?s[i+1]:0),prev=i?s[i-1]:0;
        auto pre=[&](const C* set){return ends(s,i,set);};
        auto after=[&](const C* set){return starts(s+i+1,n-i-1,set);};
        if(c==u'儿'){
            bool lex=i==0||ends(s,i+1,LEXICAL)||starts(s+i,n-i,LEXICAL);
            p[i]=!lex&&pre(SUFFIX)?U(0x8000|tone(Z_er2,5)):Z_er2;
        } else if(c==u'谁')p[i]=Z_shei2;
        else if(c==u'地'&&t&&pre(u"兴高采烈|悠闲|积极|敏锐|认真|不断|清晰|主动|不住|大胆|熟练|耐心|热情|有趣|细心|大方|温柔|自然|快乐|不停|正确|仔细|流利|飞快|卖力|愉快|平静|努力|响亮|大声|缓慢|一朵|一个一个|一字一句"))p[i]=Z_de5;
        else if(c==u'弹'&&!in(prev,u"子炮枪导炸核榴飞空霰实")&&(after(u"回|出|起|开|力|簧|性|跳|拨|射|指|琴|吉他|唱|钢琴|到|向|动|响|飞|进|起来|上")||pre(u"反|回|轻轻|会|按一下就")))p[i]=Z_tan2;
        else if(c==u'铺'&&!in(prev,u"床门店商当上下卧钱药")&&(after(u"路|设|在|开|着|床|上|到|好|平|满|地|成|垫|了")||pre(u"新|刚|重新|准备|正|正在|修|先")))p[i]=Z_pu1;
        else if(c==u'还'){
            const bool back=in(prev,u"归偿返退交送奉");
            bool also=false;
            if(t==u'给'&&!back&&!has(s+big(0,i-10),small(i,10),u'把')){
                for(int j=i+2;j<small(i+9,n);++j)also|=starts(s+j,n-j,u"看了|演示|拍了|念了|表演|录了|播放|做了|举了|展示|解释|带|寄|送|做|买|留|画|唱|准备|发了|介绍|讲|推荐|写|读|设计|安排|倒了|订|选|添|修");
            }
            if(also||after(STILL))p[i]=Z_hai2;
            else if(back||pre(u"还不")||after(u"了|完|清|回去|房贷|车贷|信用卡|欠款|借款|贷款|债务|债|利息|本金|钱|书|款|不还"))p[i]=Z_huan2;
            else if(!t||after(u"给|过|上|完|回去|回来|掉|到|吧|呢|吗")){
                bool give=!t&&pre(u"得|能|要|就|快|会|必须|该|该不该|赶紧|还没|还不|已经|没有|一直没|忘了|记得|记着|马上|及时|尽快|明天|下周|下次|按时|按期");
                for(int j=big(i-12,0);j<i;j++){
                    if(j<i-1&&(in(s[j],u"把将")||starts(s+j,i-j,u"借的|借来|借走")))give=true;
                    if(j>=i-7&&in(s[j],u"书伞钱款账费债车卡笔票杯球包盘碟")&&i-j<=5)give=true;
                }
                if(give||pre(u"图册|杂志|钥匙|借条|手机|电脑|电池|相机|充电器|耳机|东西|贷款|本子|工具|杯子|玩具|衣服|行李|雨衣"))p[i]=Z_huan2;
            }
        } else if(c==u'得'&&after(u"了奖|了第|了分|到|知|出结论|以|名|益")&&!pre(u"看|听|觉|来|记|受|找|说"))p[i]=Z_de2;
        else if(c==u'为'&&after(u"您|你|大家|你们|这个|他|她|孩子|我们|您们")&&!in(prev,u"以认成作设分改"))p[i]=Z_wei4;
        else if(c==u'扎'&&after(u"起|辫子|头发|马尾|好|成|了起来"))p[i]=Z_za1;
        else if(known[i])continue;
        else if(c==u'长'&&pre(u"很|太|有点|真|这么|好|多|比较|更|特别|不算|那么|挺")&&!after(u"大|高|出|满|成|得|个子"))p[i]=Z_chang2;
        else if(c==u'得'&&after(u"了|过奖")&&!in(prev,u"觉显记来值干做听看要使受认玩说办跑"))p[i]=Z_de2;
        else if(c==u'得'&&t&&pre(u"可能|早上|晚上|下午|中午|恐怕|一会儿|明儿|待会儿|还真|以后|之前|到时候"))p[i]=Z_dei3;
        else if(c==u'了'&&after(u"当初|当前|当天|当地|当年")&&!pre(u"一目|明|直截"))p[i]=Z_le5;
        else if(c==u'为'&&t&&has(s+big(i-14,0),small(i,14),u'以')&&after(u"标准|主要|择偶|品牌|基础|中心|目标|核心"))p[i]=Z_wei2;
        else if(c==u'地'&&t&&i&&((i>=2&&s[i-1]==s[i-2])||pre(u"飞快|开心|仔细|清楚|突然|认真|悄悄|轻声|耐心|高兴|开心|特别|慢慢|大声|温柔|顺利|自由|安静|愉快|正确|用力|准确|兴奋|起劲|自信|静静|轻轻|高声|好奇|迅速|仔细|小心|平稳|使劲|清晰|大方|尽情|清楚|快乐|熟练|缓慢|紧张|好好|着急|不慌不忙|自在|不断|欢快|卖力")))p[i]=Z_de5;
        else if(c==u'为'&&pre(u"温度|度|数值|总数|电量|气温|称"))p[i]=Z_wei2;
        else if(c==u'得'){
            if(t&&(!i||pre(u"我|你|他|她|们|还|可|就|真|先|也|非|都|没准|恐怕|明天|早晨|总|今天|大概|不行")||after(u"去一趟|去|把|再|赶快|赶紧|出门|抓紧|坐车|回家|小心点|带上|记住|准备一下|提前|注意|按时"))&&!pre(u"吓|急|快|跑|逼|忘|弄|害|写|干|认|说|听|看"))p[i]=Z_dei3;
            else if(!pre(u"取|获|赢|求|习|记"))p[i]=Z_de5;
        }
        else if(in(c,u"吗呢吧么呀嘛啦们着")&&(!t||in(c,u"们着么")))p[i]=tone(p[i],5);
        else if(c==u'了'&&!t)p[i]=Z_le5;
        else if(c==u'个'&&in(prev,u"这那个哪几每一两三四五六七八九十上整"))p[i]=Z_ge5;
        else if(c==u'行'&&in(prev,u"一两几二三四五六七八九十每各这那换按")&&!after(u"动|走|进|驶|为|人|业|星"))p[i]=Z_hang2;
        else if(c==u'一')p[i]=Z_yi1;
        else if(c==u'不')p[i]=Z_bu4;
        else if(c==prev&&in(c,u"爸妈爷奶姐哥弟妹叔宝娃"))p[i]=tone(p[i],5);
    }
    dict.patch(s,n,p,dict.custom,8);
    const C* digits=u"零一二三四五六七八九";
    dict.boundaries(s,n,known);
    int total=0;
    for(int i=0;i<n;i++){
        if(((p[i]>>5)&127)<25||((p[i]>>5)&127)>=sizeof(RHYMES)||!ztone(p[i])||(p[i]&31)>24){
            ++b.stats.unknown_han;b.err=-5;return false;
        }
        total+=!(p[i]&32768);
        if(i==n-1)continue;
        int t=ztone(p[i]),v=ztone(p[i+1]);
        C c=s[i];
        if(in(c,u"一不")&&i&&s[i-1]==s[i+1]&&!in(s[i+1],digits))t=5;
        else if(c==u'不'&&v==4)t=2;
        else if(c==u'一'&&(!i||s[i-1]!=u'第')&&!in(s[i+1],digits)&&(!i||!in(s[i-1],digits))){
            if(v==4||s[i+1]==u'个')t=2;
            else if(v>=1&&v<=3)t=4;
        }
        if(t==3&&v==3)t=2;
        p[i]=tone(p[i],t);
    }
    int j=0;
    for(int i=0;i<n;++i){
        if(p[i]&32768)continue;
        int rest=total-1-j,cc=p[i]&31,v=(p[i]>>5)&127,t=ztone(p[i]);
        for(int q=cc?0:1;q<2;++q){
            H* a=b.add(q?v:cc,q?t:0);if(!a)return false;
            a[5]=fl(known[i]&1);a[6]=fl((known[i]&2)||(i+1<n&&(p[i+1]&32768)));
            a[7]=H((known[i]>>2)*(Q/2));
            a[4+cc]=a[4+v]=frac(8,5);a[71+t]=2*Q;
            int ai=zhbuf[(s-norm)+i];
            if(ai){
                a[4]=-frac(8,5);a[5]=fl(ai==1);a[6]=fl(ai==2);a[7]=Q/2;
            }
            a[77]=fl(j==0);a[78]=fl(!rest);a[79]=unit(j,4);a[80]=unit(rest,4);
            a[81]=fl(!q);a[82]=fl(!cc);a[83]=fl(t==5);a[84]=H(4*fl(i+1<n&&(p[i+1]&32768)));
            zhmark(a,mark);a[90]=frac(small(total,18),12);
            a[91]=fl(in(s[i],u"的地得到是和们了过把被再也又在就都吗呢着吧给个要会很将把向从上下一不这那并还而让对你我他她它去来"));
            a[92]=fl(in(s[i],u"零一二三四五六七八九两百千万亿点"));
            for(int k=0;k<5;k++){a[93+k]=fl(INITIALS[cc]&(1<<k));a[98+k]=fl(RHYMES[v]&(1<<k));}
            a[103]=frac(1,rest+1);
        }
        ++j;
    }
    return true;
}
bool Front::zh(C* text,int n){
    int i=0,prev=-1;
    while(i<n){
        while(i<n&&!cn(text[i]))++i;
        if(i==n)break;
        int l=i;while(i<n&&cn(text[i]))++i;
        int end=i,mark=0;
        for(;i<n&&!cn(text[i]);++i){
            int k=zstop(text[i]);
            if(!mark||k<mark||(k==5&&mark==4))mark=k;
        }
        if(prev>=0){H* g=b.add(3,0);if(!g)return false;zhmark(g,prev);}
        if(!readzh(text+l,end-l,mark))return false;
        prev=mark;
    }
    if(prev<0){b.err=-5;return false;}
    if(!b.add(2,0))return false;
    int start=0,to=0,N=b.part->n;
    for(int k=0;k<N;++k){
        H* a=b.rows[k].a;
        if(b.rows[k].p<4){start=k;to=k+1;while(to<N&&b.rows[to].p>=4)to++;}
        int left=k-start,right=(b.rows[k].p<4)?0:to-k;
        a[0]=unit(left,6);a[1]=unit(right,6);a[2]=frac(left,big(1,left+right));a[3]=frac(k,N-1);
    }
    return true;
}
