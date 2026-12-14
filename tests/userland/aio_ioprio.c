#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/aio_abi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"AIO-IOPRIO FAIL line=%d %s errno=%d\n",__LINE__,#x,errno); exit(1); } } while (0)
enum { IOPRIO_WHO_PROCESS=1, IO_RT=1, IO_BE=2, IO_INVALID=7 };
enum { PRIO_SHIFT=13, HINT_SHIFT=3 };

static long submit(aio_context_t ctx,struct iocb *request)
{
    return syscall(SYS_io_submit,ctx,1,&request);
}

static void success(aio_context_t ctx,struct iocb *request,long expected)
{
    CHECK(submit(ctx,request)==1);
    struct io_event result;
    struct timespec timeout={2,0};
    CHECK(syscall(SYS_io_getevents,ctx,1,1,&result,&timeout)==1);
    CHECK(result.obj==(uintptr_t)request && result.data==request->aio_data &&
          result.res==expected && !result.res2);
}

static void rejected(aio_context_t ctx,struct iocb *request,int error)
{
    errno=0;
    CHECK(submit(ctx,request)==-1 && errno==error);
    struct io_event result;
    struct timespec timeout={0,0};
    CHECK(!syscall(SYS_io_getevents,ctx,0,1,&result,&timeout));
}

static void unprivileged(int fd)
{
    pid_t child=fork();
    CHECK(child>=0);
    if (!child) {
        /* Inherit the readable descriptor, not the parent's AIO context. */
        CHECK(getuid()==0 && !setuid(65534) && geteuid()==65534);
        aio_context_t ctx=0;
        CHECK(!syscall(SYS_io_setup,8,&ctx));
        char byte=0;
        struct iocb req={.aio_lio_opcode=IOCB_CMD_PREAD,.aio_fildes=fd,
            .aio_buf=(uintptr_t)&byte,.aio_nbytes=1,.aio_flags=IOCB_FLAG_IOPRIO,
            .aio_reqprio=IO_RT<<PRIO_SHIFT};
        rejected(ctx,&req,EPERM);
        req.aio_fildes=UINT32_MAX;
        rejected(ctx,&req,EBADF);
        req.aio_fildes=fd;
        req.aio_reqprio=(IO_BE<<PRIO_SHIFT)|7;
        success(ctx,&req,1);
        CHECK(byte=='x' && !syscall(SYS_io_destroy,ctx));
        _exit(0);
    }
    int status;
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
}

int main(void)
{
    setvbuf(stdout,NULL,_IONBF,0);
    struct utsname uts;
    CHECK(!uname(&uts));
    printf("AIO-IOPRIO kernel=%s\n",uts.release);
    const size_t page=sysconf(_SC_PAGESIZE);
    char *data=NULL, *result=NULL;
    CHECK(!posix_memalign((void **)&data,page,page) &&
          !posix_memalign((void **)&result,page,page));
    memset(data,'x',page);
    char path[]="/tmp/aio-ioprio.XXXXXX";
    int fd=mkstemp(path);
    CHECK(fd>=0 && write(fd,data,page)==(ssize_t)page && !fsync(fd));
    int direct=open(path,O_RDONLY|O_DIRECT);
    CHECK(direct>=0 && !unlink(path));
    aio_context_t ctx=0;
    CHECK(!syscall(SYS_io_setup,8,&ctx));
    long task_priority=(IO_BE<<PRIO_SHIFT)|6;
    CHECK(!syscall(SYS_ioprio_set,IOPRIO_WHO_PROCESS,0,task_priority));
    struct iocb req={.aio_data=0x91,.aio_lio_opcode=IOCB_CMD_PREAD,.aio_fildes=fd,
        .aio_buf=(uintptr_t)result,.aio_nbytes=1,.aio_reqprio=(int16_t)(IO_INVALID<<PRIO_SHIFT)};
    success(ctx,&req,1);             /* The flag is required to interpret aio_reqprio. */
    CHECK(result[0]=='x');
    req.aio_flags=IOCB_FLAG_IOPRIO;
    rejected(ctx,&req,EINVAL);
    req.aio_reqprio=1;                /* NONE with a nonzero level. */
    rejected(ctx,&req,EINVAL);
    req.aio_reqprio=(IO_BE<<PRIO_SHIFT)|(2<<HINT_SHIFT);
    success(ctx,&req,1);
    CHECK(syscall(SYS_ioprio_get,IOPRIO_WHO_PROCESS,0)==task_priority);
    req.aio_fildes=direct;
    req.aio_nbytes=page;
    memset(result,0,page);
    success(ctx,&req,page);
    CHECK(!memcmp(result,data,page));
    req=(struct iocb){.aio_lio_opcode=IOCB_CMD_FDSYNC,.aio_fildes=fd,
       .aio_flags=IOCB_FLAG_IOPRIO,.aio_reqprio=(int16_t)(IO_INVALID<<PRIO_SHIFT)};
    success(ctx,&req,0);             /* FDSYNC does not interpret the RW priority. */
    unprivileged(fd);
    CHECK(!syscall(SYS_io_destroy,ctx) && !close(direct) && !close(fd));
    free(result);free(data);
    puts("AIO-IOPRIO PASS: hint admission, error order, default, direct, and unprivileged RT");
    if (getpid()==1) reboot(RB_POWER_OFF);
    return 0;
}
