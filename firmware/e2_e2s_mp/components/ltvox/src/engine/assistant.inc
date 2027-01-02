// Reuse the number scratch as a per-position letter marker after normalization.
// Preserve English phrases like "OpenAI" and "the AI", and all explicit punctuation.
static int assistant(C* s,C* marker,int n) {
    int w=0;
    for(int i=0;i<n;){
        int r=i+2;
        if(r<=n && s[i]==u'A' && s[i+1]==u'I' && (!i||(!latin(s[i-1])&&!dig(s[i-1])))){
            while(r<n && white(s[r]))++r;
            int l=w;
            while(l && white(s[l-1]))--l;
            if(r+1<n && s[r]==u'助' && s[r+1]==u'理' && (!l||(!latin(s[l-1])&&!dig(s[l-1])))){
                if(l && cn(s[l-1]))w=l;
                marker[w]=1;s[w++]=u'诶';
                marker[w]=2;s[w++]=u'爱';
                i=r;
                continue;
            }
        }
        marker[w]=0;s[w++]=s[i++];
    }
    s[w]=s[w+1]=0;
    return w;
}
