#include "text8.h"
#include <string.h>
namespace {
using B=uint8_t;
using I=uint32_t;
using U=uint16_t;
using C=char16_t;
using H=int16_t;
constexpr int Q=4096,MAXC=CH8_TEXT_CP,COUNT=512,EN_MAX=128;
#include "flags.inc"
#include "cues16.inc"
inline int small(int a,int b){return a<b?a:b;}
inline int big(int a,int b){return a>b?a:b;}
inline H frac(int a,int b){return H((Q*a+b/2)/b);}
inline H unit(int a,int b){return frac(small(a,b),b);}
inline H fl(bool f){return f?Q:0;}
inline int numb(C x){return x-u'0';}
inline bool dig(C x){return x>=u'0'&&x<=u'9';}
inline bool latin(C x){return (x>=u'a'&&x<=u'z')||(x>=u'A'&&x<=u'Z');}
inline bool cn(C x){return x>=0x4e00&&x<=0x9fff;}
inline bool white(C c){return c==32||c==9||c==13||c==10||c==0x3000;}
inline char lower(C c){return char(c>='A'&&c<='Z'?c+32:c);}
inline U le16(const B* a){return U(a[0]|(U(a[1])<<8));}
inline I le32(const B* a){return I(le16(a))|(I(le16(a+2))<<16);}
template<class T> bool in(T c,const T* s){for(;*s;s++)if(*s==c)return true;return false;}
template<class T> bool eq(const T* a,const T* b){while(*a&&*a==*b){++a;++b;}return *a==*b;}
template<class T> int len(const T* a){int n=0;while(a[n])++n;return n;}
template<class T> bool oneof(const T* a,int n,const T* s){
    if(!n)return false;
    while(*s){
        if(*s=='|'){++s;continue;}
        int k=0;while(s[k]&&s[k]!='|')++k;
        if(k==n){int i=0;while(i<n&&a[i]==s[i])i++;if(i==n)return true;}
        s+=k;
    }
    return false;
}
bool wordset(const char* k,const char* dict){return oneof(k,len(k),dict);}
bool has(const C* a,int n,C c){for(int i=0;i<n;++i)if(a[i]==c)return true;return false;}
bool edge(const C* a,int n,const C* s,bool last){
    while(s&&*s){
        if(*s=='|'){++s;continue;}
        int k=0;while(s[k]&&s[k]!='|')k++;
        if(k<=n){
            int start=last?n-k:0;
            int j=0;while(j<k&&a[start+j]==s[j])++j;
            if(j==k)return true;
        }
        s+=k;
    }
    return false;
}
bool ends(const C* a,int n,const C* s){return edge(a,n,s,true);}
bool starts(const C* a,int n,const C* s){return edge(a,n,s,false);}
struct Lex {
    const B *base,*phr,*lex,*custom,*eng,*last;
    bool load(const void* mem,size_t n){
        const B* p=(const B*)mem;
        if(!p||n<64||memcmp(p,"CH8LEX01",8)||le32(p+8)!=n)return false;
        I off[5];
        for(int i=0;i<5;++i){
            off[i]=le32(p+12+4*i);
            if(off[i]>=n||off[i]<64||(i&&off[i]<=off[i-1]))return false;
        }
        if(off[1]-off[0]<41984||off[2]-off[1]<2628||off[3]-off[2]<332||off[4]-off[3]<332||n-off[4]<8)return false;
        base=p+off[0];phr=p+off[1];lex=p+off[2];custom=p+off[3];eng=p+off[4];last=p+n;
        return le32(eng)<=(n-off[4])/2;
    }
    unsigned lengths(const C* s,int n,const B* z,int bits)const{
        const B* data=z+4*(1+(20992>>bits));
        const int block=(*s-0x4e00)>>bits,head=*s&((1<<bits)-1);
        const B* c=data+le32(z+block*4);const B* stop=data+le32(z+block*4+4);
        unsigned answer=0;
        while(c<stop&&*c<=head){
            const int f=c[0],l=c[1]&15,m=c[1]>>4;c+=2;
            if(f==head&&l>=2&&l<=5&&l<=n){
                int j=1;while(j<l&&s[j]==le16(c+(j-1)*2))j++;
                if(j==l)answer|=1u<<l;
            }
            c+=2*(l-1)+3*m;
        }
        return answer;
    }
    void boundaries(const C* s,int n,B* cue)const{
        int score[COUNT+1];score[n]=0;
        for(int i=n-1;i>=0;--i){
            int best=score[i+1]+(in(s[i],cue_function)?6:0),jump=1;
            unsigned a=lengths(s+i,n-i,lex,8),b=lengths(s+i,n-i,phr,5);
            for(int j=2;j<=small(5,n-i);j++){
                int val;
                if((a&(1u<<j))||oneof(s+i,j,cue_common))val=j==2?125:j==3?245:325;
                else if(b&(1u<<j))val=j==2?88:j==3?168:288;
                else if(j==2&&s[i]==s[i+1])val=90;
                else continue;
                val+=score[i+j];
                if(val>best){best=val;jump=j;}
            }
            score[i]=best;cue[i]=B(jump);
        }
        for(int i=0;i<n;){
            int jump=cue[i];
            for(int j=0;j<jump;++j)cue[i+j]=B((j==0)+2*(j+1==jump)+4*small(3,jump-1));
            i+=jump;
        }
    }
    void patch(const C* s,int n,U* py,const B* z,int bits,B* covered=nullptr)const{
        const B* data=z+4*(1+(20992>>bits));
        for(int i=0;i<n;){
            const int block=(s[i]-0x4e00)>>bits,head=s[i]&((1<<bits)-1);
            const B* c=data+le32(z+block*4);const B* stop=data+le32(z+block*4+4);
            int best=0,num=0;const B* sub=nullptr;
            while(c<stop&&*c<=head){
                const int f=c[0],l=c[1]&15,m=c[1]>>4;c+=2;
                if(f==head&&l>best&&i+l<=n){
                    int j=1;while(j<l&&s[i+j]==le16(c+(j-1)*2))j++;
                    if(j==l){best=l;num=m;sub=c+(l-1)*2;}
                }
                c+=2*(l-1)+3*m;
            }
            for(int k=0;k<num;k++,sub+=3)py[i+sub[0]]=le16(sub+1);
            if(covered)for(int j=0;j<best;++j)covered[i+j]=1;
            i+=best?best:1;
        }
    }
    int english(const char* word,B* out)const;
};
struct Phone {B p,t;U forced;H a[104];};
static_assert(sizeof(Phone)==212,"P8 size");
struct Part {int32_t en,left,right,rest,n;};
struct Head {char id[8];int32_t style,n;};
static_assert(sizeof(Part)==20&&sizeof(Head)==16,"P8 header");
struct Builder {
    B* mem;size_t used,max;
    Part* part;Phone* rows;Ch8TextStat stats;int err;
    void init(void* out,size_t cap,int style){
        mem=(B*)out;used=16;max=cap;stats={};err=0;part=nullptr;rows=nullptr;
        Head h={{'C','H','8','P','0','0','0','1'},style,0};memcpy(out,&h,16);
    }
    bool begin(bool en,bool mix,int pause){
        if(stats.parts>=CH8_TEXT_PARTS){err=-4;return false;}
        if(used+20>max){err=-6;return false;}
        part=(Part*)(mem+used);*part={en,mix?(stats.parts?2:7):-1,mix?2:-1,pause,0};
        ++stats.parts;used+=20;rows=(Phone*)(mem+used);
        return add(1,0)!=nullptr;
    }
    H* add(int p,int t){
        if(stats.phones>=CH8_TEXT_PHONES){err=-4;return nullptr;}
        if(used+212>max){err=-6;return nullptr;}
        Phone* r=rows+part->n++;++stats.phones;used+=212;
        memset(r,0,212);r->p=B(p);r->t=B(t);return r->a;
    }
    int finish(bool mix){
        if(!stats.parts)return -5;
        if(mix)part->right=12;
        ((Head*)mem)->n=stats.parts;
        return int(used);
    }
};
struct Token {char word[34];B ph[48];B n;char stop;bool spelled,func;};
struct Front {
    Lex dict;Builder b;
    C src[MAXC+2],norm[COUNT+2],zhbuf[COUNT+2];
    union {
        struct {U py[COUNT];B covered[COUNT];} z;
        Token words[EN_MAX];
    };
    int nw,nout;
    static void* operator new(size_t,void* p)noexcept{return p;}
    int decode(const char*,size_t);
    bool put(C x){if(nout>=COUNT){b.err=-4;return false;}norm[nout++]=x;return true;}
    void literal(const C* s){while(*s&&put(*s))++s;}
    void literal(const char* s){while(*s&&put(C(*s)))++s;}
    void decimal(const C*,int,bool);
    void englishnum(int);
    void chinesenum(const C*,int,bool);
    int normal(int);
    bool zh(C*,int);
    bool readzh(const C*,int,int);
    bool en(const C*,int);
    bool addtoken(const C*,int,bool);
    bool spell(char);
    int route(int,bool);
};
#include "han.inc"
#include "eng.inc"
#include "normalize.inc"
#include "assistant.inc"
}
size_t ch8_text_bytes(void){return sizeof(Front);}
int ch8_text_plan(const void* lex,size_t lex_size,const char* text,size_t text_size,int style,
                  void* scratch,size_t scratch_size,void* output,size_t capacity,Ch8TextStat* stat){
    if(!text||!scratch||!output||scratch_size<sizeof(Front)||style<0||style>3||((uintptr_t(scratch)|uintptr_t(output))&7))return -1;
    if(capacity<16)return -6;
    Front* f=new(scratch)Front;
    if(!f->dict.load(lex,lex_size))return -3;
    f->b.init(output,capacity,style);
    int n=f->decode(text,text_size);if(n<0)return n;
    n=f->normal(n);if(n<0)return n;
    n=assistant(f->norm,f->zhbuf,n);
    bool mix=false;for(int i=0;i<n;i++)mix|=latin(f->norm[i]);
    int result=f->route(n,mix);
    if(stat)*stat=f->b.stats;
    return result;
}
