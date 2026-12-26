/* Linux, GCC, GNU ld. This translation unit includes the private HTTP/2
 * implementation for sizeof and boundary checks. Exclude its separate .o file. */
#include "cHTTPX_http2.c"
#include "cHTTPX_app.h"
#include "cHTTPX_metrics.h"
#include <poll.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <assert.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <inttypes.h>

/* A separate control run enables TCP_NODELAY on both revisions. */
static int control;
int __real_accept(int,struct sockaddr*,socklen_t*);
int __real_connect(int,const struct sockaddr*,socklen_t);
static void no_delay(int fd) {
    int on=1;
    assert(setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&on,sizeof(on))==0);
}
int __wrap_accept(int fd,struct sockaddr* addr,socklen_t* len) {
    int peer=__real_accept(fd,addr,len);
    if(control && peer>=0) no_delay(peer);
    return peer;
}
int __wrap_connect(int fd,const struct sockaddr* addr,socklen_t len) {
    if(control) no_delay(fd);
    return __real_connect(fd,addr,len);
}

typedef struct { uint64_t calls, bytes; } stats_t;
static _Thread_local stats_t allocs;
void *__real_malloc(size_t);
void *__real_calloc(size_t,size_t);
void *__real_realloc(void *,size_t);
char *__real_strdup(const char *);
void *__wrap_malloc(size_t n) { ++allocs.calls; allocs.bytes+=n; return __real_malloc(n); }
void *__wrap_calloc(size_t n,size_t width) { ++allocs.calls; allocs.bytes+=n*width; return __real_calloc(n,width); }
void *__wrap_realloc(void *old,size_t n) { ++allocs.calls; allocs.bytes+=n; return __real_realloc(old,n); }
char *__wrap_strdup(const char *s) { ++allocs.calls; allocs.bytes+=strlen(s)+1; return __real_strdup(s); }

static uint64_t ns(void) {
    struct timespec t;
    assert(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;
}
static chttpx_serv_t server;
static chttpx_serv_t* live;
static chttpx_route_t entries[1000];
static chttpx_route_t *routes[1000];
static char paths[1000][32];
static unsigned char payload[65536];
static void json(chttpx_request_t *r, chttpx_response_t *s) {
    (void)r;
    *s=cHTTPX_ResJson(200,"{\"ok\":true}");
}
static void borrowed(chttpx_request_t *r, chttpx_response_t *s) {
    (void)r;
    s->status=200; s->content_type="application/json";
    s->body=(const unsigned char *)"{\"ok\":true}";
    s->body_size=11;
}
static void binary(chttpx_request_t *r, chttpx_response_t *s) {
    (void)r;
    *s=cHTTPX_ResBinary(200,"application/octet-stream",payload,sizeof(payload));
}

static int cmp(const void *x,const void *y) {
    uint64_t a=*(const uint64_t *)x, b=*(const uint64_t *)y;
    return (a>b)-(a<b);
}
static void report(const char *label, uint64_t *dt, int count, stats_t mem) {
    uint64_t total=0;
    for(int i=0;i<count;i++) total+=dt[i];
    qsort(dt,count,sizeof(*dt),cmp);
    printf("%s,%d,%.1f,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",",
       label,count,(double)total/count,dt[count/2],dt[count*95/100],dt[count*99/100]);
    if (mem.calls) printf("%.2f,%.1f\n",(double)mem.calls/count,(double)mem.bytes/count);
    else puts(",");
}
#ifndef SAMPLES
#define SAMPLES 1200
#endif
enum { N=SAMPLES, WARM=120 };
static int samples, warmup;
static uint64_t dt[N];
_Static_assert(N % 8 == 0, "batch size");

static void core(const char *label,int nroutes,chttpx_handler_t handler,const char *suffix) {
    server.routes_count=nroutes;
    entries[nroutes-1].handler=handler;
    char headers[2048];
    int n=snprintf(headers,sizeof(headers),"GET %s%s HTTP/1.1\r\nHost: localhost\r\nUser-Agent: test\r\nX-Request-ID: bench\r\n\r\n",paths[nroutes-1],suffix);
    assert(n>0 && (size_t)n<sizeof(headers));
    size_t body_size=handler==binary ? sizeof(payload) : 11;
    const void *expected=handler==binary ? (const void *)payload : (const void *)"{\"ok\":true}";
    uint64_t hash=5381;
    for(size_t j=0;j<body_size;j++) hash=hash*33+((const unsigned char*)expected)[j];
    char etag[64]; snprintf(etag,sizeof(etag),"Etag: \"%llx\"\r\n",(unsigned long long)hash);
    for(int i=-WARM;i<N;i++){
        if(i==0)allocs=(stats_t){0};
        size_t size=0; char *out=NULL;
        uint64_t t=ns();
        int rc=_chttpx_execute_prefetched(nroutes == 1000 ? live : &server,-1,NULL,headers,(size_t)n,NULL,0,NULL,0,NULL,&out,&size);
        assert(rc==0 && size>body_size && !memcmp(out,"HTTP/1.1 200",12));
        if(i==-1){
            assert(!memcmp(out+size-body_size,expected,body_size));
            assert(chttpx_memmem(out,size,etag,strlen(etag)));
        }
        free(out);
        if(i>=0)dt[i]=ns()-t;
    }
    report(label,dt,N,allocs);
}

static void check_headers(void){
    chttpx_h2_stream_t *stream=calloc(1,sizeof(*stream));
    assert(stream);
    strcpy(stream->method,"CONNECT"); strcpy(stream->path,"/"); strcpy(stream->authority,"localhost");
    char field[32], value[3001]; memset(value,'a',3000); value[3000]=0;
    for(int i=0;i<5;i++){
        snprintf(field,sizeof(field),"x-field-%d",i);
        value[0]='A'+i;
        size_t len=i==0 ? 8 : 3000;
        assert(h2_stream_add_header(stream,(const uint8_t *)field,strlen(field),(const uint8_t *)value,len)==0);
    }
    chttpx_h2_server_t c={.server=&server,.fd=-1};
    chttpx_request_t *r=h2_websocket_request_create(&c,stream);
    assert(r && r->headers_count==6);
    for(int i=0;i<5;i++){
        snprintf(field,sizeof(field),"x-field-%d",i);
        const char *v=h2_request_header(stream,field);
        assert(v && v[0]=='A'+i && strlen(v)==(i==0?8:3000));
        assert(!strcmp(cHTTPX_HeaderGet(r,field),v));
    }
    stream->websocket_request=r;
    while(stream->headers_count<MAX_HEADERS)
        assert(h2_stream_add_header(stream,(const uint8_t *)"x",1,(const uint8_t *)value,3000)==0);
    assert(!stream->error_status);
    assert(h2_stream_add_header(stream,(const uint8_t *)"x",1,(const uint8_t *)value,1)==0);
    assert(stream->error_status==431);
    h2_stream_free(stream);
}

static int pairfd[2];
static stats_t server_mem;
static void *serve(void *unused) {
    (void)unused;
    allocs=(stats_t){0};
    int rc=_chttpx_http2_serve(&server,pairfd[1],NULL);
    server_mem=allocs;
    assert(rc==0);
    close(pairfd[1]);
    return NULL;
}
static int finished,ok,bodies;
static int header_cb(nghttp2_session *s,const nghttp2_frame *f,const uint8_t *name,size_t n,const uint8_t *value,size_t len,uint8_t flags,void *arg){
    (void)s;(void)f;(void)flags;(void)arg;
    if(n==7 && !memcmp(name,":status",7)){
        assert(len==3 && !memcmp(value,"200",3)); ++ok;
    }
    return 0;
}
static int data_cb(nghttp2_session *s,uint8_t flags,int32_t sid,const uint8_t *data,size_t len,void *arg) {
    (void)s;(void)flags;(void)sid;(void)arg;
    assert(len<=11 && !memcmp(data,"{\"ok\":true}"+bodies%11,len));
    bodies+=(int)len;
    return 0;
}
static int close_cb(nghttp2_session *s,int32_t sid,uint32_t code,void *arg){
    (void)s;(void)sid;(void)arg;
    assert(!code); ++finished;
    return 0;
}
static void flush_client(nghttp2_session *s) {
    const uint8_t *p=NULL; ssize_t left;
    while((left=nghttp2_session_mem_send(s,&p))>0){
        while(left>0) {
            ssize_t n=write(pairfd[0],p,(size_t)left);assert(n>0);
            p+=n; left-=n;
        }
    }
    assert(left==0);
}
static void http2(const char *label,int batch,int tcp){
    server.routes_count=1; entries[0].handler=json;
    finished=ok=bodies=0;
    pthread_t tid;
    if (tcp) {
        struct sockaddr_in addr={.sin_family=AF_INET,.sin_port=htons(live->port),.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
        pairfd[0]=socket(AF_INET,SOCK_STREAM,0);
        int on=1;
        assert(setsockopt(pairfd[0],IPPROTO_TCP,TCP_NODELAY,&on,sizeof(on))==0);
        assert(connect(pairfd[0],(void*)&addr,sizeof(addr))==0);
    } else {
        assert(socketpair(AF_UNIX,SOCK_STREAM,0,pairfd)==0);
        assert(pthread_create(&tid,NULL,serve,NULL)==0);
    }
    nghttp2_session_callbacks *cb=NULL;
    assert(!nghttp2_session_callbacks_new(&cb));
    nghttp2_session_callbacks_set_on_header_callback(cb,header_cb);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cb,data_cb);
    nghttp2_session_callbacks_set_on_stream_close_callback(cb,close_cb);
    nghttp2_session *s=NULL;
    assert(!nghttp2_session_client_new(&s,cb,NULL));
    nghttp2_session_callbacks_del(cb);
    assert(!nghttp2_submit_settings(s,NGHTTP2_FLAG_NONE,NULL,0));
    nghttp2_nv h[]={h2_nv(":method","GET"),h2_nv(":scheme","http"),h2_nv(":authority","localhost"),
        h2_nv(":path",paths[0]),h2_nv("user-agent","test"),h2_nv("x-request-id","bench")};
    uint8_t buf[32768];
    int target=0;
    for(int i=-warmup;i<samples;i+=batch){
        uint64_t t=ns();
        for(int j=0;j<batch;j++) assert(nghttp2_submit_request(s,NULL,h,CHTTPX_ARRAY_LEN(h),NULL,NULL)>0);
        target+=batch;
        flush_client(s);
        while(finished<target) {
            ssize_t n=read(pairfd[0],buf,sizeof(buf));
            assert(n>0 && nghttp2_session_mem_recv(s,buf,(size_t)n)==n);
            flush_client(s);
        }
        assert(ok==target && bodies==11*target);
        if(i>=0) dt[i/batch]=ns()-t;
    }
    nghttp2_session_del(s);
    shutdown(pairfd[0],SHUT_WR);
    if(!tcp) assert(!pthread_join(tid,NULL));
    close(pairfd[0]);
    /* Print batch latencies. Server allocations include warm-up, normalized to one request. */
    stats_t avg={server_mem.calls*(samples/batch)/(samples+warmup),server_mem.bytes*(samples/batch)/(samples+warmup)};
    report(label,dt,samples/batch,tcp ? (stats_t){0} : avg);
}
static void remote(void) {
    static chttpx_request_t req;
    static chttpx_response_t res;
    req._server=live;
    for(int i=-warmup;i<samples;i++) {
        if(i==0)allocs=(stats_t){0};
        uint64_t t=ns();
        assert(cHTTPX_Call(&req,"loopback","GET",paths[0],&res)==0);
        assert(res.status==200 && res.body_size==11 && !memcmp(res.body,"{\"ok\":true}",11));
        cHTTPX_ResponseCleanup(&res);
        if(i>=0)dt[i]=ns()-t;
    }
    report("remote",dt,samples,allocs);
}

/* Snapshot scheduling with more idle HTTP/2 clients than pool threads. */
static void idle_probe(void) {
    static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
                                  "\x00\x00\x00\x04\x00\x00\x00\x00\x00";
    struct sockaddr_in addr={.sin_family=AF_INET,.sin_port=htons(live->port),.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    struct pollfd peers[40];
    for(int i=0;i<40;i++) {
        int fd=socket(AF_INET,SOCK_STREAM,0);
        assert(fd>=0 && connect(fd,(void*)&addr,sizeof(addr))==0);
        peers[i]=(struct pollfd){.fd=fd,.events=POLLIN};
        assert(cHTTPX_SendAll(fd,preface,sizeof(preface)-1)==0);
    }
    usleep(300000);
    int ready=poll(peers,40,0);
    chttpx_runtime_metrics_t metrics;
    assert(cHTTPX_ServerRuntimeMetrics(live,&metrics)==0);
    fprintf(stderr,"idle40 ready=%d busy=%" PRIu64 " queued=%" PRIu64 "\n",
            ready,metrics.active_workers,metrics.worker_queue_depth);
    for(int i=0;i<40;i++) close(peers[i].fd);
}

int main(void) {
    setvbuf(stdout,NULL,_IOLBF,0);
    control = getenv("BENCH_NODELAY") != NULL;
    samples = control ? N : 80;
    warmup = control ? WARM : 16;
    assert(samples <= N);
    chttpx_app_t app;
    assert(cHTTPX_AppInit(&app)==0);
    chttpx_config_t config=cHTTPX_DefaultConfig();
    config.port=0;
    live=cHTTPX_AppServer(&app,"bench",&config);
    assert(live);
    chttpx_router_t router=cHTTPX_RoutePathPrefix(live,"");
    char url[128];
    snprintf(url,sizeof(url),"http://127.0.0.1:%u",live->port);
    assert(cHTTPX_AppRemote(&app,"loopback",url)==0);
    server.initialized=true; server.max_header_size=16383;server.request_id_enabled=true;
    server.max_body_size=1024*1024;server.max_upload_size=1024*1024;
    server.routes=routes;
    for(int i=0;i<1000;i++){
        snprintf(paths[i],sizeof(paths[i]),"/api/v1/test/%04d",i);
        assert(cHTTPX_Get(&router,paths[i],json));
        entries[i].method="GET"; entries[i].path=paths[i]; entries[i].handler=json; routes[i]=&entries[i];
    }
    memset(payload,42,sizeof(payload));
    fprintf(stderr,"request=%zu response=%zu stream=%zu headers=%zu\n",sizeof(chttpx_request_t),
       sizeof(chttpx_response_t),sizeof(chttpx_h2_stream_t),sizeof(((chttpx_request_t*)0)->headers));
    assert(cHTTPX_AppStart(&app)==0);
    /* Short alternating pairs isolate the TCP path from the in-process tests. */
    if (getenv("BENCH_TCP_ONLY"))
    {
        http2("tcp", 1, 1);
        http2("tcp8", 8, 1);
        cHTTPX_AppShutdown(&app);
        return 0;
    }

    if(control) {
        check_headers();
        core("json",1,json,"");
        core("borrowed",1,borrowed,"");
        core("query10",1,json,"?a=1&b=2&c=3&d=4&e=5&f=6&g=7&h=8&i=9&j=10");
        core("last1000",1000,json,"");
        core("bin64k",1,binary,"");
        http2("h2single",1,0);
        http2("h2batch8",8,0);
    }
    http2("tcp",1,1);
    http2("tcp8",8,1);
    remote();
    if(control) idle_probe();
    cHTTPX_AppShutdown(&app);
    return 0;
}
