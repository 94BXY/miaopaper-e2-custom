#pragma once
#include "flow_text.h"

// Apply pronunciation overrides before choosing prosodic boundaries.
// The caller owns the tags and the UTF-8 validator. Raw transport counts never
// include substitutions or synthetic spaces.
class TriTerms {
    Ch8Read source;
    void* opaque;
    size_t bytes=0;
    char raw[96];
    unsigned rd=0,end=0;
    bool eof=false,error=false;
    static constexpr unsigned mask=31;
    uint8_t key[mask+1]{};
    unsigned pos=0,have=0;
    int prev=-1;
    const char* pending=nullptr;
    bool split=false;

    static int lower(int c){return c>='A'&&c<='Z'?c+32:c;}
    static bool digit(int c){return c>='0'&&c<='9';}
    static bool name(int c){return digit(c)||(lower(c)>='a'&&lower(c)<='z');}
    static int clean(int c){return c=='_'?' ':c;}

    int at(unsigned off){
        while(rd+off>=end){
            if(eof)return -1;
            if(rd){
                end-=rd;
                for(unsigned i=0;i<end;i++)raw[i]=raw[rd+i];
                rd=0;
            }
            const size_t room=sizeof(raw)-end;
            const int n=source(opaque,raw+end,room);
            if(n<=0||size_t(n)>room||size_t(n)>SIZE_MAX-bytes){
                error=n!=0;
                eof=true;
                return -1;
            }
            bytes+=size_t(n);
            end+=unsigned(n);
        }
        return uint8_t(raw[rd+off]);
    }
    int normalized(){
        const int c=at(0);
        if(c<0)return c;
        // Only fullwidth ASCII letters, digits, '#', '+' and '.' participate
        // in the vocabulary match. The text engine handles other punctuation.
        if(c==0xef){
            const int h=at(1);
            if(h==0xbc||h==0xbd){
                const int l=at(2);
                if(l>=0x80&&l<=0xbf){
                    const int a=0x20+(h-0xbc)*64+(l-0x80);
                    // Tags are an ASCII transport feature parsed after this
                    // filter. A fullwidth digit must never manufacture a tag
                    // from "[０1]" or "[0１]". Leave such digits to the later
                    // text decoder. The 23-byte match limit leaves enough
                    // ring history for the two preceding bytes even at wrap.
                    if(digit(a)){
                        const unsigned k=pos+have;
                        const int tail=key[(k-1)&mask];
                        if(tail=='['||(tail=='0'&&key[(k-2)&mask]=='[')){
                            ++rd;
                            return c;
                        }
                    }
                    if(name(a)||a=='#'||a=='+'||a=='.'){rd+=3;return a;}
                }
            }
        }
        ++rd;
        return c;
    }
    int peek(unsigned i){
        // The generator bounds the longest key to 23 bytes, plus lookahead.
        while(i>=have){
            const int c=normalized();
            if(c<0)return -1;
            key[(pos+have++)&mask]=uint8_t(c);
        }
        return key[(pos+i)&mask];
    }
    void advance(unsigned n){
        prev=key[(pos+n-1)&mask];
        pos=(pos+n)&mask;
        have-=n;
    }
    bool expand(int c){
        const int ch=lower(c);
        if(ch!='.'&&(ch<'a'||ch>'z'))return false;
        struct Entry{const char* key;const char* spoken;bool numbered;};
#include "tri_terms_table.inc"
        const unsigned bucket=ch=='.'?0:unsigned(ch-'a'+1);
        for(unsigned j=first[bucket];j<first[bucket+1];++j){
            const Entry& e=entries[j];
            unsigned n=1;
            while(e.key[n]&&lower(clean(peek(n)))==e.key[n])++n;
            if(e.key[n])continue;
            const int next=peek(n);
            // In terms.js the version-number rule precedes '_' removal.
            const bool insert=e.numbered&&prev!='_'&&digit(next);
            if(name(next)&&!insert)continue;
            advance(n);
            pending=e.spoken;split=insert;
            return true;
        }
        return false;
    }
public:
    TriTerms(Ch8Read read, void* context): source(read), opaque(context){}
    size_t consumed()const { return bytes; }
    int read(char* dst,size_t cap) {
        size_t n=0;
        while(n<cap&&!error){
            if(pending){
                while(n<cap&&*pending)dst[n++]=*pending++;
                if(!*pending)pending=nullptr;
                continue;
            }
            if(split){dst[n++]=' ';split=false;continue;}
            // Return a partial packet rather than block on the next UART
            // request, except when resolving a match or a fullwidth character.
            if(n&&rd==end&&!have)break;
            const int c=peek(0);
            if(c<0)break;
            if(!name(prev)&&expand(c))continue;
            dst[n++]=char(clean(c));
            advance(1);
        }
        return error?CH8_READ_ERROR:int(n);
    }
};
static_assert(sizeof(TriTerms)<=192,"unexpected reader stack size");
