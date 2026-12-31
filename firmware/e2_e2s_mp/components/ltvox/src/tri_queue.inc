// All UART state lives on the main task. One complete acknowledged line
// fits in the UART FIFO, even with CRLF. Longer input uses /read's PULL.
enum { LIVE_BYTES=96, LIVE_DEPTH=4, JOIN_GUARD=SAMPLE_HZ*1200/1000,
       JOIN_DENSE=SAMPLE_HZ*2300/1000, JOIN_DENSE_APPEND=SAMPLE_HZ*2400/1000 };
typedef struct {
    char data[LIVE_BYTES+1];
    unsigned n;
    bool overflow;
} LiveLine;
static struct {
    LiveLine rx;
    char queue[LIVE_DEPTH][LIVE_BYTES+1];
    unsigned rd,queued,pending,claimed;
    uint32_t base;
    bool active,rendering;
} live;
static unsigned default_voice=1;

static bool ascii_letter(unsigned char c)
{
    return (c>='A' && c<='Z') || (c>='a' && c<='z');
}

// Spellings and numbers can expand even one short UART packet to almost
// 256 phones. Voice tags consume no encoder time. This is a conservative
// admission heuristic, not a change to text normalization or pronunciation.
static uint32_t spelling_budget(const char *text,unsigned length)
{
    enum { THRESHOLD=12 };
    uint16_t positions[THRESHOLD];
    unsigned score=0;
    for(const char *p=text,*end=text+length;p<end;++p){
        if(*p=='[' && end-p>=4 && p[1]=='0' && p[2]>='1' && p[2]<='3' && p[3]==']'){
            p+=3;
            continue;
        }
        if((*p>='0' && *p<='9') || (*p>='A' && *p<='Z') ||
           (ascii_letter(*p) && (p==text || !ascii_letter(p[-1])) &&
            (p+1==end || !ascii_letter(p[1])))){
            // Avoid classifying an entire English page as one dense line.
            positions[score%THRESHOLD]=(uint16_t)(p-text);
            ++score;
            if(score>=THRESHOLD && (p-text)-positions[score%THRESHOLD]<LIVE_BYTES)
                return JOIN_DENSE;
        }
    }
    return JOIN_GUARD;
}

static uint32_t join_guard(const char *text)
{
    return spelling_budget(text,(unsigned)strlen(text));
}

// Accept only a whole tag surrounded by optional horizontal whitespace.
// Inline tags must be processed at the text-plan boundary by the frontend.
static unsigned bare_voice(const char *p)
{
    while(*p==' '||*p=='\t')++p;
    if(p[0]!='['||p[1]!='0'||p[2]<'1'||p[2]>'3'||p[3]!=']')return 0;
    unsigned id=(unsigned)(p[2]-'0');
    p+=4;
    while(*p==' '||*p=='\t')++p;
    return *p?0:id;
}

static void choose_voice(unsigned id)
{
    default_voice=id;
    if(live.pending)printf("VOICE_DEFER %02u reason=superseded\n",live.pending);
    live.pending=live.rendering?id:0;
    printf("VOICE %02u apply=%s\n",id,
           live.rendering?"pending":live.active?"next_text":"default");
    fflush(stdout);
}

static void enqueue_live(const char *p,unsigned n)
{
    unsigned id=bare_voice(p);
    if(id){choose_voice(id);return;}
    if(p[0]=='/')puts("LIVE_REJECT wait for READY before slash commands");
    else if(ch8_validate_tags(p,n)!=0)puts("LIVE_REJECT invalid voice tags or empty text");
    else if(live.queued==LIVE_DEPTH)puts("LIVE_REJECT queue full");
    else {
        unsigned idx=(live.rd+live.queued)%LIVE_DEPTH;
        memcpy(live.queue[idx],p,n+1);
        ++live.queued;
        printf("QUEUED lines=%u bytes=%u join=pending\n",live.queued,n);
    }
    fflush(stdout);
}

static void live_begin(void)
{
    if(live.active||!job.play)return;
    live.active=true;
    printf("LIVE READY max=%d slots=%u\n",LIVE_BYTES,LIVE_DEPTH-live.queued);
    fflush(stdout);
}

// Nonblocking and bounded: ch8_service(), the PCM producer, and waiting
// for an audio timer may all visit this function from the same task.
static void poll_live(void)
{
    if(!live.active)return;
    uint8_t c;
    LiveLine *rx=&live.rx;
    for(unsigned i=0;i<LIVE_BYTES+2&&esp_rom_output_rx_one_char(&c)==0;++i){
        if(c=='\r'||c=='\n'){
            rx->data[rx->n]=0;
            if(rx->overflow){
                puts("LIVE_REJECT invalid line or over 96 bytes");
                fflush(stdout);
            }else if(rx->n)enqueue_live(rx->data,rx->n);
            rx->n=0;
            rx->overflow=false;
        }else if(!c||rx->n==LIVE_BYTES)rx->overflow=true;
        else rx->data[rx->n++]=(char)c;
    }
}

// A completed input has released line[]. Reuse it for the next item so a
// dequeue frees its slot immediately. Parsing never touches this buffer.
static void dequeue_live(void)
{
    strcpy(line,live.queue[live.rd]);
    live.rd=(live.rd+1)%LIVE_DEPTH;
    --live.queued;
    printf("JOIN %s lines=%u\n",live.active?"current":"next_stream",live.queued);
    fflush(stdout);
}

void ch8_console_poll(void)
{
    poll_source();
}

// The engine checks for a switch only at a safe boundary. If an explicit
// tag won at the previous boundary, the request still sets the default.
static void finish_claim(void)
{
    if(live.claimed){
        printf("VOICE_DEFER %02u reason=tag_or_end\n",live.claimed);
        fflush(stdout);
        live.claimed=0;
    }
}

// Re-encoding a live span can cost hundreds of milliseconds before
// the decoder produces another frame. Leave requests pending while
// the FIFO is low. A new text span can still claim them at no replay cost.
bool ch8_voice_can_switch(unsigned phones)
{
    if(!job.armed)return true;
    const uint32_t reserve=12160u+88u*phones; // 760 ms + 5.5 ms per phone
    return audio_stream_queued()>=reserve;
}

unsigned ch8_voice_pending(void)
{
    finish_claim();
    poll_source();
    unsigned id=live.pending;
    live.pending=0;
    live.claimed=id;
    return id;
}

// offset is relative to a single ch8_say invocation, while the stream
// timebase also includes any earlier lines in this same dialogue.
void ch8_voice_applied(unsigned id,unsigned offset)
{
    live.claimed=0;
    uint32_t sample=live.base+offset;
    uint32_t queued=job.play?audio_stream_queued():0;
    uint32_t played=job.count>=queued?job.count-queued:0;
    printf("VOICE_APPLIED %02u sample=%" PRIu32 " queued=%" PRIu32 " lead=%" PRIu32 "\n",
           id,sample,queued,sample>played?sample-played:0);
    fflush(stdout);
}

// Leave the existing audio stream open while it has enough buffered PCM
// to start another short sentence. This overlaps normal playback drain,
// never inserts silence, and can be preempted by an arriving utterance.
static esp_err_t listen_for_append(void)
{
    if(live.queued||audio_stream_queued()<=JOIN_GUARD)return ESP_OK;
    esp_err_t rc=audio_stream_arm();
    if(rc!=ESP_OK)return rc;
    job.armed=true;
    uint32_t prev=audio_stream_queued();
    int64_t last=esp_timer_get_time();
    while(!live.queued && prev>JOIN_GUARD){
        vTaskDelay(1);
        poll_live();
        uint32_t now=audio_stream_queued();
        int64_t t=esp_timer_get_time();
        if(now!=prev)last=t;
        else if(t-last>=250000)return ESP_ERR_TIMEOUT;
        prev=now;
    }
    return ESP_OK;
}

// The head of the queue can change after its first acknowledgement.
// Re-check the actual audio still in flight before committing to another
// encoder pass. An unstarted stream can accumulate input without a gap.
static bool join_current(void)
{
    if(!live.queued)return false;
    if(!job.armed)return true;
    // The current stream drains even while a dense new line is encoded.
    uint32_t guard=join_guard(live.queue[live.rd]);
    return audio_stream_queued()>=(guard==JOIN_DENSE?JOIN_DENSE_APPEND:guard);
}

static int64_t expected_elapsed_us(uint32_t played,uint32_t underrun)
{
    int64_t n=(int64_t)played+underrun;
#if LTVOX_PDM
    // Two 100-point DMA blocks per hop. Round the final partial block
    // up, then account for one complete hop of zero PCM for the filter.
    const int64_t dma_samples=C3_HOP/2;
    n=((n+dma_samples-1)/dma_samples)*dma_samples+C3_HOP;
#if LTVOX_PDM_EXACT
    return (n*125+1)/2;
#else
    return (n*624+5)/10;
#endif
#else
    return ((n+1)*125+1)/2;
#endif
}
