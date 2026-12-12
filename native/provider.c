/* SPDX-License-Identifier: Apache-2.0
 * Hosted POSIX transport. TCP/TLS is libcurl connect-only; UDP uses OS sockets.
 * Callers own handles; one thread per connection, close exactly once.
 */
#define _POSIX_C_SOURCE 200809L
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif
#include <curl/curl.h>
#include <stdint.h>
#include <stddef.h>
#include <limits.h>
#include <string.h>
#if !defined(_WIN32)
#include <pthread.h>
#include <poll.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#endif

static CURLcode init_result=CURLE_FAILED_INIT;
#if defined(_WIN32)
static INIT_ONCE init_once=INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK init_curl(PINIT_ONCE once,PVOID param,PVOID *context){
    (void)once;(void)param;(void)context;
    init_result=curl_global_init(CURL_GLOBAL_DEFAULT);return TRUE;
}
static void ensure_init(void){InitOnceExecuteOnce(&init_once,init_curl,NULL,NULL);}
static int64_t now_ms(void){return (int64_t)GetTickCount64();}
static void close_socket(curl_socket_t fd){closesocket(fd);}
static int socket_again(void){int e=WSAGetLastError();return e==WSAEWOULDBLOCK||e==WSAEINTR;}
static int socket_nonblocking(curl_socket_t fd){u_long yes=1;return ioctlsocket(fd,FIONBIO,&yes)==0?0:-1;}
#else
static pthread_once_t init_once=PTHREAD_ONCE_INIT;
static void init_curl(void){init_result=curl_global_init(CURL_GLOBAL_DEFAULT);}
static void ensure_init(void){pthread_once(&init_once,init_curl);}
static int64_t now_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)!=0)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static void close_socket(curl_socket_t fd){close(fd);}
static int socket_again(void){return errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR;}
static int socket_nonblocking(curl_socket_t fd){return fcntl(fd,F_SETFD,FD_CLOEXEC)==0&&fcntl(fd,F_SETFL,O_NONBLOCK)==0?0:-1;}
#endif
static int wait_fd(curl_socket_t fd,short events,int64_t deadline){
    for(;;){
        int64_t now=now_ms();if(now<0)return -3;
        int64_t left=deadline-now;if(left<0)left=0;
#if defined(_WIN32)
        WSAPOLLFD p={fd,events,0};
        int rc=WSAPoll(&p,1,left>INT_MAX?INT_MAX:(int)left);
#else
        struct pollfd p={fd,events,0};
        int rc=poll(&p,1,left>INT_MAX?INT_MAX:(int)left);
#endif
        if(rc>0)return (p.revents&POLLNVAL)?-3:0;
        if(rc==0)return -2;
        if(!socket_again())return -3;
    }
}
int32_t nq_net_connect(const char *url,int32_t timeout_ms,const char *ca_file,void *out){
    if(!out)return -1;
    *(uint64_t*)out=0;
    if(!url||timeout_ms<=0||(strncmp(url,"http://",7)!=0&&strncmp(url,"https://",8)!=0))return -1;
    ensure_init();if(init_result!=CURLE_OK)return -3;
    CURL *c=curl_easy_init();if(!c)return -3;
    CURLcode rc;
#define SET(option,value) do{rc=curl_easy_setopt(c,option,value);if(rc!=CURLE_OK)goto fail;}while(0)
    SET(CURLOPT_URL,url); SET(CURLOPT_PROTOCOLS_STR,"http,https");
    SET(CURLOPT_CONNECT_ONLY,1L);SET(CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);
    SET(CURLOPT_PROXY,"");SET(CURLOPT_NOSIGNAL,1L);
    SET(CURLOPT_CONNECTTIMEOUT_MS,(long)timeout_ms);SET(CURLOPT_TIMEOUT_MS,(long)timeout_ms);
    SET(CURLOPT_SSL_VERIFYPEER,1L);SET(CURLOPT_SSL_VERIFYHOST,2L);
    if(ca_file&&*ca_file)SET(CURLOPT_CAINFO,ca_file);
    rc=curl_easy_perform(c);if(rc!=CURLE_OK)goto fail;
    *(uint64_t*)out=(uint64_t)(uintptr_t)c;return 0;
fail:
    curl_easy_cleanup(c);return rc==CURLE_OPERATION_TIMEDOUT?-2:-3;
#undef SET
}
void nq_net_close(uint64_t h){if(h)curl_easy_cleanup((CURL*)(uintptr_t)h);}
intptr_t nq_net_send(uint64_t h,void *data,size_t n,int32_t timeout_ms){
    if(!h||(!data&&n)||n>INTPTR_MAX||timeout_ms<=0)return -1;
    if(!n)return 0;
    CURL *c=(CURL*)(uintptr_t)h;curl_socket_t fd=CURL_SOCKET_BAD;
    if(curl_easy_getinfo(c,CURLINFO_ACTIVESOCKET,&fd)!=CURLE_OK||fd==CURL_SOCKET_BAD)return -3;
    int64_t now=now_ms();if(now<0)return -3;
    int64_t deadline=now+timeout_ms;
    for(;;){
        size_t sent=0;CURLcode rc=curl_easy_send(c,data,n,&sent);
        if(rc==CURLE_OK&&sent)return (intptr_t)sent;
        if(rc!=CURLE_AGAIN&&rc!=CURLE_OK)return -3;
        int status=wait_fd(fd,POLLOUT,deadline);if(status)return status;
        if(now_ms()>=deadline)return -2;
    }
}
intptr_t nq_net_recv(uint64_t h,void *data,size_t n,int32_t timeout_ms){
    if(!h||(!data&&n)||n>INTPTR_MAX||timeout_ms<=0)return -1;
    if(!n)return 0;
    CURL *c=(CURL*)(uintptr_t)h;curl_socket_t fd=CURL_SOCKET_BAD;
    if(curl_easy_getinfo(c,CURLINFO_ACTIVESOCKET,&fd)!=CURLE_OK||fd==CURL_SOCKET_BAD)return -3;
    int64_t now=now_ms();if(now<0)return -3;int64_t deadline=now+timeout_ms;
    for(;;){
        size_t received=0;CURLcode rc=curl_easy_recv(c,data,n,&received);
        if(rc==CURLE_OK)return (intptr_t)received;
        if(rc!=CURLE_AGAIN)return -3;
        int status=wait_fd(fd,POLLIN,deadline);if(status)return status;
        if(now_ms()>=deadline)return -2;
    }
}
/* Blocking OS resolver, returns first numeric address (NUL terminated). */
intptr_t nq_net_resolve(const char *host,void *output,size_t cap){
    if(!host||!*host||!output||cap<1||cap>UINT_MAX)return -1;
    ensure_init();if(init_result!=CURLE_OK)return -3;
    struct addrinfo hints={0},*list=NULL;hints.ai_family=AF_UNSPEC;hints.ai_socktype=SOCK_STREAM;
    if(getaddrinfo(host,NULL,&hints,&list)!=0)return -3;
    int rc=getnameinfo(list->ai_addr,list->ai_addrlen,output,(socklen_t)cap,NULL,0,NI_NUMERICHOST);
    freeaddrinfo(list);
    if(rc!=0)return -3;
    return (intptr_t)strlen(output);
}
/* Connected UDP; each operation is one datagram. */
/* Preserve the legacy signed descriptor ABI without truncating WinSock handles.
 * A handle outside int32 range fails closed. A pointer-width API can be added
 * independently without changing existing callers. */
int32_t nq_udp_open(const char *host,const char *port){
    if(!host||!port)return -1;
    ensure_init();if(init_result!=CURLE_OK)return -3;
    struct addrinfo hints={0},*list=NULL;hints.ai_family=AF_UNSPEC;hints.ai_socktype=SOCK_DGRAM;
    if(getaddrinfo(host,port,&hints,&list)!=0)return -3;
    curl_socket_t fd=CURL_SOCKET_BAD;
    for(struct addrinfo *a=list;a;a=a->ai_next){
        fd=socket(a->ai_family,a->ai_socktype,a->ai_protocol);
        if(fd==CURL_SOCKET_BAD)continue;
        if((uint64_t)(uintptr_t)fd<=INT32_MAX&&socket_nonblocking(fd)==0&&connect(fd,a->ai_addr,(socklen_t)a->ai_addrlen)==0)break;
        close_socket(fd);fd=CURL_SOCKET_BAD;
    }
    freeaddrinfo(list);return fd==CURL_SOCKET_BAD?-3:(int32_t)fd;
}
void nq_udp_close(int32_t fd){if(fd>=0)close_socket((curl_socket_t)fd);}
intptr_t nq_udp_send(int32_t fd,void *p,size_t n,int32_t timeout_ms){
    if(fd<0||(!p&&n)||n>65507||timeout_ms<=0)return -1;
    int64_t now=now_ms();if(now<0)return -3;int64_t deadline=now+timeout_ms;
    for(;;){
#if defined(_WIN32)
        int sent=send((SOCKET)fd,(const char*)p,(int)n,0);
#else
        ssize_t sent=send(fd,p,n,0);
#endif
        if(sent>=0)return (size_t)sent==n?(intptr_t)sent:-3;
        if(!socket_again())return -3;
        int rc=wait_fd((curl_socket_t)fd,POLLOUT,deadline);if(rc)return rc;
        if(now_ms()>=deadline)return -2;
    }
}
intptr_t nq_udp_recv(int32_t fd,void *p,size_t n,int32_t timeout_ms){
    if(fd<0||(!p&&n)||n>INT_MAX||timeout_ms<=0)return -1;
    int64_t now=now_ms();if(now<0)return -3;int64_t deadline=now+timeout_ms;
    for(;;){
#if defined(_WIN32)
        int got=recv((SOCKET)fd,(char*)p,(int)n,0);
        if(got>=0)return (intptr_t)got;
        if(WSAGetLastError()==WSAEMSGSIZE)return -4;
#else
        struct iovec iov={p,n};struct msghdr msg={0};msg.msg_iov=&iov;msg.msg_iovlen=1;
        ssize_t got=recvmsg(fd,&msg,0);
        if(got>=0)return (msg.msg_flags&MSG_TRUNC)?-4:got;
#endif
        if(!socket_again())return -3;
        int rc=wait_fd((curl_socket_t)fd,POLLIN,deadline);if(rc)return rc;
        if(now_ms()>=deadline)return -2;
    }
}
