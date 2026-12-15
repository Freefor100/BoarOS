#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) {fprintf(stderr,"UNIX WAITALL line %d: %s (errno %d)\n",__LINE__,#x,errno);exit(1);} } while (0)
enum continuation { SPLIT, EOF_PREFIX, SIGNAL_PREFIX, SAME_CREDS, OTHER_CREDS, RIGHTS, TIME_BUDGET };
struct outcome {
    char data[5]; /* Observe the actual receive copy, not a pre-syscall marker. */
    ssize_t size;
    uint64_t started_ms, elapsed_ms;
    pid_t pid;
    int right, has_creds, done;
};
static volatile sig_atomic_t interrupted;
static void caught(int signal) { (void)signal; interrupted=1; }

static uint64_t now_ms(void)
{
    struct timespec now;
    CHECK(!clock_gettime(CLOCK_MONOTONIC,&now));
    return (uint64_t)now.tv_sec*1000U+(uint64_t)now.tv_nsec/1000000U;
}

static void timeout(int fd, int ms)
{
    struct timeval time={.tv_sec=ms/1000,.tv_usec=(ms%1000)*1000};
    CHECK(!setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&time,sizeof(time)));
}

static void send_right(int socket, int fd)
{
    char data[]="cd";
    struct iovec iov={data,2};
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(fd))]; } control={0};
    struct msghdr msg={.msg_iov=&iov,.msg_iovlen=1,.msg_control=control.bytes,
                       .msg_controllen=sizeof(control.bytes)};
    struct cmsghdr *cmsg=CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level=SOL_SOCKET;
    cmsg->cmsg_type=SCM_RIGHTS;
    cmsg->cmsg_len=CMSG_LEN(sizeof(fd));
    memcpy(CMSG_DATA(cmsg),&fd,sizeof(fd));
    CHECK(sendmsg(socket,&msg,0)==2);
}

static int receive_vector(int fd, struct outcome *out, int flags)
{
    struct iovec iov[3]={{out->data,1},{NULL,0},{out->data+1,4}};
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(struct ucred))+CMSG_SPACE(sizeof(int))]; } control={0};
    struct msghdr msg={.msg_iov=iov,.msg_iovlen=3,.msg_control=control.bytes,
                       .msg_controllen=sizeof(control.bytes)};
    int result=(int)recvmsg(fd,&msg,flags);
    CHECK(!msg.msg_flags);
    out->right=-1;
    for (struct cmsghdr *c=CMSG_FIRSTHDR(&msg); result>=0 && c; c=CMSG_NXTHDR(&msg,c)) {
        CHECK(c->cmsg_level==SOL_SOCKET);
        if (c->cmsg_type==SCM_CREDENTIALS) {
            struct ucred cred;
            CHECK(c->cmsg_len==CMSG_LEN(sizeof(cred)));
            memcpy(&cred,CMSG_DATA(c),sizeof(cred));
            out->has_creds=1;
            out->pid=cred.pid;
        } else {
            CHECK(c->cmsg_type==SCM_RIGHTS && c->cmsg_len==CMSG_LEN(sizeof(int)));
            memcpy(&out->right,CMSG_DATA(c),sizeof(int));
        }
    }
    return result;
}

static void immediate(void)
{
    int fd[2], channel[2];
    struct outcome result={0};
    CHECK(!socketpair(AF_UNIX,SOCK_STREAM,0,fd));
    CHECK(!pipe(channel));
    timeout(fd[1],400);
    CHECK(recv(fd[1],result.data,5,MSG_WAITALL|MSG_DONTWAIT)==-1 && errno==EAGAIN);
    CHECK(recv(fd[1],result.data,5,MSG_WAITALL)==-1 && errno==EAGAIN);
    CHECK(send(fd[0],"ab",2,0)==2);
    send_right(fd[0],channel[0]);
    CHECK(receive_vector(fd[1],&result,MSG_WAITALL|MSG_PEEK)==4);
    CHECK(!memcmp(result.data,"abcd",4) && result.right>=0);
    CHECK(!close(result.right));
    CHECK(receive_vector(fd[1],&result,MSG_WAITALL|MSG_DONTWAIT)==4);
    CHECK(!memcmp(result.data,"abcd",4) && result.right>=0);
    CHECK(write(channel[1],"Q",1)==1 && read(result.right,result.data,1)==1 && result.data[0]=='Q');
    CHECK(!close(result.right));
    CHECK(send(fd[0],"x",1,0)==1);
    timeout(fd[1],1500);
    uint64_t before=now_ms();
    CHECK(recv(fd[1],result.data,5,MSG_WAITALL|MSG_PEEK)==1 && result.data[0]=='x');
    CHECK(now_ms()-before<1000U);
    CHECK(!fcntl(fd[1],F_SETFL,O_NONBLOCK));
    CHECK(recv(fd[1],result.data,5,MSG_WAITALL)==1 && result.data[0]=='x');
    CHECK(recv(fd[1],result.data,5,MSG_WAITALL)==-1 && errno==EAGAIN);
    CHECK(!shutdown(fd[0],SHUT_WR));
    CHECK(!recv(fd[1],result.data,5,MSG_WAITALL));
    CHECK(!close(channel[0]) && !close(channel[1]) && !close(fd[0]) && !close(fd[1]));
    puts("UNIX WAITALL immediate/peek/rights PASS");
}

static void continuation(enum continuation kind)
{
    const int with_creds=kind==SAME_CREDS || kind==OTHER_CREDS || kind==SIGNAL_PREFIX;
    int fd[2], channel[2], one=1;
    CHECK(!socketpair(AF_UNIX,SOCK_STREAM,0,fd));
    if (kind==RIGHTS) CHECK(!pipe(channel));
    if (with_creds) CHECK(!setsockopt(fd[1],SOL_SOCKET,SO_PASSCRED,&one,sizeof(one)));
    timeout(fd[1],kind==TIME_BUDGET?400:3000);
    struct outcome *out=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
    CHECK(out!=MAP_FAILED);
    CHECK(send(fd[0],"ab",2,0)==2);
    pid_t reader=fork();
    CHECK(reader>=0);
    if (!reader) {
        struct sigaction action={.sa_handler=caught,.sa_flags=SA_RESTART};
        CHECK(!sigaction(SIGUSR1,&action,NULL));
        uint64_t before=now_ms();
        __atomic_store_n(&out->started_ms,before,__ATOMIC_RELEASE);
        out->size=(kind==SPLIT || kind==EOF_PREFIX || kind==TIME_BUDGET)
            ?recv(fd[1],out->data,5,MSG_WAITALL):receive_vector(fd[1],out,MSG_WAITALL);
        out->elapsed_ms=now_ms()-before;
        if (kind==SIGNAL_PREFIX) CHECK(interrupted);
        if (kind==RIGHTS) {
            char data;
            CHECK(out->right>=0 && read(out->right,&data,1)==1 && data=='Q');
            CHECK(!close(out->right));
        }
        __atomic_store_n(&out->done,1,__ATOMIC_RELEASE);
        _exit(0);
    }
    while (__atomic_load_n(&out->data[1],__ATOMIC_ACQUIRE)!='b' &&
           !__atomic_load_n(&out->done,__ATOMIC_ACQUIRE)) usleep(1000);
    CHECK(out->data[0]=='a' && out->data[1]=='b' && !__atomic_load_n(&out->done,__ATOMIC_ACQUIRE));
    pid_t writer=0;
    switch (kind) {
    case SPLIT: case SAME_CREDS:
        CHECK(send(fd[0],"cde",3,0)==3);
        break;
    case EOF_PREFIX:
        CHECK(!shutdown(fd[0],SHUT_WR));
        break;
    case SIGNAL_PREFIX:
        CHECK(!kill(reader,SIGUSR1));
        break;
    case TIME_BUDGET: {
        uint64_t started=__atomic_load_n(&out->started_ms,__ATOMIC_ACQUIRE);
        while (now_ms()-started<240U) usleep(1000);
        CHECK(now_ms()-started<300U);
        CHECK(!__atomic_load_n(&out->done,__ATOMIC_ACQUIRE) && send(fd[0],"c",1,0)==1);
        break;
    }
    case OTHER_CREDS:
        writer=fork();
        CHECK(writer>=0);
        if (!writer) { CHECK(send(fd[0],"cde",3,0)==3); _exit(0); }
        break;
    case RIGHTS:
        send_right(fd[0],channel[0]);
        CHECK(write(channel[1],"Q",1)==1);
        CHECK(!close(channel[0]) && !close(channel[1]));
        break;
    }
    int status;
    CHECK(waitpid(reader,&status,0)==reader && !status && __atomic_load_n(&out->done,__ATOMIC_ACQUIRE));
    int expected=kind==SPLIT || kind==SAME_CREDS?5:kind==RIGHTS?4:kind==TIME_BUDGET?3:2;
    CHECK(out->size==expected && !memcmp(out->data,"abcde",(size_t)expected));
    if (kind==SAME_CREDS || kind==OTHER_CREDS) CHECK(out->has_creds && out->pid==getpid());
    if (kind==SIGNAL_PREFIX) CHECK(!out->has_creds);
    if (kind==TIME_BUDGET) CHECK(out->elapsed_ms>=350U && out->elapsed_ms<570U);
    if (kind==OTHER_CREDS) {
        CHECK(waitpid(writer,&status,0)==writer && !status);
        struct outcome next={0};
        CHECK(receive_vector(fd[1],&next,MSG_WAITALL|MSG_DONTWAIT)==3);
        CHECK(!memcmp(next.data,"cde",3) && next.has_creds && next.pid==writer);
    }
    CHECK(!munmap(out,4096));
    CHECK(!close(fd[0]) && !close(fd[1]));
    printf("UNIX WAITALL continuation %d PASS\n",kind);
}

int main(void)
{
    setvbuf(stdout,NULL,_IONBF,0);
    alarm(20);
    immediate();
    for (int kind=SPLIT;kind<=TIME_BUDGET;kind++) continuation((enum continuation)kind);
    puts("UNIX WAITALL ALL PASS");
    if (getpid()==1) { CHECK(!reboot(RB_POWER_OFF)); for (;;) pause(); }
    return 0;
}
