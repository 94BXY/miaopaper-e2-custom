// UTF-8 input and bounded date, number, unit and mixed-language normalization.
int Front::decode(const char* p,size_t n){
    int pos=0;
    for(size_t i=0;i<n;){
        I v=B(p[i++]);int extra=0;
        if(v>=128){
            if(v<194||v>244)return -2;
            extra=v<224?1:v<240?2:3;
            v&=I(127>>(extra+1));
            if(n-i<size_t(extra))return -2;
            for(int j=0;j<extra;j++){
                B low=B(p[i++]);if((low&192)!=128)return -2;v=(v<<6)|(low&63);
            }
            if((extra==2&&v<2048)||(extra==3&&v<65536)||(v>=0xd800&&v<=0xdfff)||v>0x10ffff)return -2;
        }
        if(!v)return -2;
        if((v>=0x3400&&v<=0x4dbf)||(v>=0xf900&&v<=0xfaff))return -5;
        if(v==0xfeff)continue;
        if(v>65535){
            if(v>=0x20000&&v<0x32400)return -5;
            v=32;
        }
        if(v>=0xff01&&v<=0xff5e)v-=0xfee0;
        if(v==0x2019||v==0x2018)v='\'';
        if(v==0x2212||v==0x2013||v==0x2014)v='-';
        if(pos>=MAXC)return -4;
        src[pos++]=C(v);
    }
    src[pos]=src[pos+1]=0;
    return pos;
}
static int toint(const C* s,int n){
    int a=0;for(int i=0;i<n;i++)a=a*10+numb(s[i]);return a;
}
static const C zhnums[]=u"零一二三四五六七八九";
void Front::chinesenum(const C* s,int n,bool digits){
    if(n<=0){put(u'零');return;}
    if(digits||n>12||(n>1&&*s=='0')){
        for(int i=0;i<n;++i)put(zhnums[numb(s[i])]);
        return;
    }
    bool written=false,gap=false;int unitgroup=-1;
    for(int i=0;i<n;i++){
        int k=n-1-i,x=numb(s[i]);
        if(!x){gap=written;continue;}
        if(gap&&!(unitgroup==k/4+1&&k%4==3))put(u'零');
        unitgroup=k/4;
        gap=false;
        if(x!=1||written||k%4!=1)put(zhnums[x]);
        if(k%4)put(u" 十百千"[k%4]);
        written=true;
        if(k/4){
            int j=1;while(j<=k%4&&s[i+j]=='0')j++;
            if(j>k%4)put(u" 万亿"[k/4]);
        }
    }
    if(!written)put(u'零');
}
void Front::englishnum(int k){
    static const char* const ones[]={"zero","one","two","three","four","five","six","seven","eight","nine","ten","eleven","twelve","thirteen","fourteen","fifteen","sixteen","seventeen","eighteen","nineteen"};
    static const char* const tens[]={"zero","ten","twenty","thirty","forty","fifty","sixty","seventy","eighty","ninety"};
    if(k<20){literal(ones[k]);put(' ');return;}
    if(k<100){literal(tens[k/10]);put(' ');if(k%10)englishnum(k%10);return;}
    int div=k<1000?100:1000;
    englishnum(k/div);literal(k<1000?"hundred ":"thousand ");
    if(k%div)englishnum(k%div);
}
void Front::decimal(const C* s,int n,bool english){
    int dot=0;while(dot<n&&dig(s[dot]))++dot;
    if(english){
        put(' ');
        if(dot>4||s[0]=='0'){for(int i=0;i<dot;i++)englishnum(numb(s[i]));}
        else englishnum(toint(s,dot));
        if(dot<n){literal("point ");for(int j=dot+1;j<n;j++)englishnum(numb(s[j]));}
    }else{
        chinesenum(s,dot,false);
        if(dot<n){put(u'点');chinesenum(s+dot+1,n-dot-1,true);}
    }
}
static bool isword(const C* p,int n,const char* s){
    int k=0;
    while(*s){if(k==n||!latin(p[k])||lower(p[k])!=*s)return false;++k;++s;}
    return k==n;
}
static const char* unitname(const C* p,int n,bool one){
    struct Unit {const char* key;const char* name;const char* singular;};
    static const Unit units[]={
        {"hz","hertz",nullptr},{"khz","kilohertz",nullptr},{"mhz","megahertz",nullptr},{"ghz","gigahertz",nullptr},
        {"kb","kilobytes","kilobyte"},{"mb","megabytes","megabyte"},{"gb","gigabytes","gigabyte"},
        {"mbps","megabits per second","megabit per second"},{"gbps","gigabits per second","gigabit per second"},
        {"fps","frames per second","frame per second"},{"ms","milliseconds","millisecond"}};
    for(const Unit& u:units)if(isword(p,n,u.key))return (one&&u.singular)?u.singular:u.name;
    return nullptr;
}
static int skipspace(const C* s,int i,int n){while(i<n&&white(s[i]))++i;return i;}
static int readnum(const C* s,int i,int n){while(i<n&&dig(s[i]))++i;return i;}
static bool isname(C c){return dig(c)||latin(c);}
static bool caps(C c){return c>='A'&&c<='Z';}
static bool hasfield(const C* s,int n){
    while(n&&(white(s[n-1])||in(s[n-1],u"为是:")))n--;
    return ends(s,n,u"号码|尾号|编号|型号|验证码|电话|密码|序列号|门牌号|房间号");
}
int Front::normal(int n){
    nout=0;
    bool haszh=false,hasen=false;
    for(int i=0;i<n;i++){
        haszh|=cn(src[i]);
        if(src[i]==u'°'){
            int j=skipspace(src,i+1,n);
            if(j<n&&in(src[j],u"cCfF")){i=j;continue;}
        }
        hasen|=latin(src[i]);
    }
    bool pure=hasen&&!haszh;
    bool enrun=pure;
    for(int i=0;i<n&&!b.err;){
        C c=src[i],prev=i?src[i-1]:0;
        if(white(c)){
            int j=skipspace(src,i,n);
            if(nout&&j<n&&!((cn(prev)&&(dig(src[j])||(in(src[j],u"+-")&&dig(src[j+1]))))||
                            ((dig(prev)||prev=='%')&&cn(src[j])&&!enrun)))put(' ');
            i=j;continue;
        }
        if(c==u'°'||c==u'℃'||c==u'℉'){
            int j=skipspace(src,i+1,n);C q=c==u'°'?src[j]:c;
            bool cel=in(q,u"cC℃"),fahr=in(q,u"fF℉");
            if(pure)literal(cel?" degrees Celsius ":fahr?" degrees Fahrenheit ":" degrees ");
            else{literal(cel?u"摄氏度":fahr?u"华氏度":u"度");enrun=false;}
            i=c==u'°'&&(cel||fahr)?j+1:i+1;continue;
        }
        if(latin(c)){
            enrun=true;
            if(!latin(prev)&&caps(c)&&src[i+1]=='.'&&i+2<n&&caps(src[i+2])){
                while(i+2<n&&src[i+1]=='.'&&caps(src[i+2])){put(src[i]);i+=2;}
                put(src[i++]);if(i+1<n&&src[i]=='.')++i;
                continue;
            }
            if(!latin(prev)&&i+5<=n&&isword(src+i,2,"wi")&&in(src[i+2],u"- ")&&isword(src+i+3,2,"fi")&&!latin(src[i+5])){
                literal("wifi");i+=5;continue;
            }
            if(!latin(prev)&&i+6<=n&&lower(c)=='e'&&in(src[i+1],u"- ")&&isword(src+i+2,4,"mail")&&!latin(src[i+6])){
                literal("email");i+=6;continue;
            }
            if(!latin(prev)&&lower(c)=='c'&&src[i+1]=='#'){literal("C sharp ");i+=2;continue;}
            if(i+7<=n&&(isword(src+i,3,"rtx")||isword(src+i,3,"gtx"))){
                int j=i+3+(in(src[i+3],u"- ")?1:0);
                if(readnum(src,j,n)==j+4&&src[j]!='0'&&src[j+2]!='0'){
                    for(int k=0;k<3;k++)put(src[i+k]);
                    decimal(src+j,2,true);decimal(src+j+2,2,true);i=j+4;continue;
                }
            }
            put(c);++i;continue;
        }
        bool sign=in(c,u"+-")&&dig(src[i+1])&&!isname(prev);
        if(dig(c)||sign){
            int a=i+int(sign),j=readnum(src,a,n),l=j-a;
            if(!pure&&!latin(prev)&&l==4&&in(src[j],u"-/.")){
                int m=readnum(src,j+1,n);
                if(m>j+1&&m<=j+3&&in(src[m],u"-/.")){
                    int d=readnum(src,m+1,n);
                    if(d>m+1&&d<=m+3){
                        chinesenum(src+a,l,true);put(u'年');
                        int s=j+1+(src[j+1]=='0'&&m>j+2);chinesenum(src+s,m-s,false);put(u'月');
                        s=m+1+(src[m+1]=='0'&&d>m+2);chinesenum(src+s,d-s,false);put(u'日');
                        enrun=false;i=d;continue;
                    }
                }
            }
            if(l<=2&&toint(src+a,l)<24&&src[j]==':'&&readnum(src,j+1,n)==j+3&&src[j+1]<'6'){
                int end=j+3,h=toint(src+a,l),mi=toint(src+j+1,2);
                if(pure){
                    put(' ');englishnum(h);
                    if(!mi)literal("o'clock ");
                    else{if(mi<10)literal("oh ");englishnum(mi);}
                }else{
                    int s=a+(l==2&&src[a]=='0');chinesenum(src+s,j-s,false);put(u'点');
                    bool sec=src[end]==':'&&readnum(src,end+1,n)==end+3&&src[end+1]<'6';
                    if(!sec&&!mi)put(u'整');
                    else for(int k=0;k<=int(sec);k++){
                        int t=j+1+k*3;
                        if(src[t]=='0'&&src[t+1]=='0')put(u'零');else chinesenum(src+t,2,false);
                        put(k?u'秒':u'分');
                    }
                    if(sec)end+=3;
                    enrun=false;
                }
                i=end;continue;
            }
            if(!pure&&!latin(prev)&&src[j]=='/'&&dig(src[j+1])){
                int e=readnum(src,j+1,n);chinesenum(src+j+1,e-j-1,false);literal(u"分之");chinesenum(src+a,l,false);
                enrun=false;i=e;continue;
            }
            int size=0;for(int k=a;k<j;k++)zhbuf[size++]=src[k];
            while(src[j]==','&&readnum(src,j+1,n)==j+4){
                for(int k=1;k<=3;k++)zhbuf[size++]=src[j+k];
                j+=4;
            }
            if(src[j]=='.'&&dig(src[j+1])){
                int e=readnum(src,j+1,n);while(j<e)zhbuf[size++]=src[j++];
            }
            int m=skipspace(src,j,n),e=m;while(e<n&&latin(src[e]))++e;
            const char* unit=(m!=e&&!dig(src[e])&&!latin(prev))?unitname(src+m,e-m,size==1&&c=='1'):nullptr;
            const bool percent=src[m]=='%';
            bool product=latin(prev)||(size==1&&in(c,u"23458")&&e==m+1&&in(src[m],u"dkDKgG"));
            bool field=in(src[m],u"年月日点分秒度米个次台元千万百℃°℉");
            bool speakEn=pure||unit||product||(enrun&&!field&&!percent);
            if(!speakEn&&percent)literal(u"百分之");
            if(sign){
                if(speakEn)literal(c=='+'?" plus ":" minus ");
                else put(c=='+'?u'正':u'负');
            }
            if(!speakEn&&size==l&&(((l==3||l==4)&&src[m]==u'年')||hasfield(src,i)||
                            (l>=7&&!in(src[m],u"万亿年月日个次米元人辆台张秒"))))chinesenum(zhbuf,l,true);
            else decimal(zhbuf,size,speakEn);
            if(percent&&speakEn)literal(" percent ");
            if(unit){literal(unit);put(' ');}
            enrun=speakEn;i=unit?e:percent?m+1:j;
            continue;
        }
        if(cn(c))enrun=false;
        if(c==u'~'||c==u'至'){
            if(dig(prev)&&(dig(src[i+1])||in(src[i+1],u"+-"))&&!pure)c=u'到';
        }
        if(enrun&&c=='&')literal(" and ");
        else if(enrun&&c=='+')literal(" plus ");
        else put(c);
        if(!pure&&in(c,u"。?!;:"))enrun=false;
        ++i;
    }
    while(nout&&white(norm[nout-1]))--nout;
    norm[nout]=norm[nout+1]=0;
    return b.err?b.err:nout;
}
int Front::route(int n,bool mix){
    int pause=0;
    for(int i=0;i<n;){
        while(i<n&&!latin(norm[i])&&!cn(norm[i]))++i;
        if(i==n)break;
        bool english=latin(norm[i]);int first=i++;
        while(i<n&&!(english?cn(norm[i]):latin(norm[i])))++i;
        int end=i;
        while(end>first&&white(norm[end-1]))--end;
        if(!b.begin(english,mix,pause))return b.err;
        if(!(english?en(norm+first,end-first):zh(norm+first,end-first)))return b.err;
        while(end>first&&in(norm[end-1],u"”’\"') ]】"))--end;
        C c=end>first?norm[end-1]:0;
        pause=in(c,u"!?。.")?27:in(c,u",;:…")?15:c==u'、'?9:0;
    }
    return b.finish(mix);
}
