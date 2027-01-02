// Binder protocol-8 death recipients, scatter/gather fixups, pool limits and
// nested synchronous callback routing.
#define _GNU_SOURCE
#include "../../Include/Bifrost/BinderABI.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
static int checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr,"Binder features check %d line %d errno=%d\n",checks,__LINE__,errno); return 1; } } while (0)
static unsigned char output[1024];
static struct bf_binder_write_read wr;
static int send_command(int fd, uint32_t cmd, const void* value, int read_result) {
    unsigned char input[128]; size_t size = cmd ? 4 + ((cmd >> 16) & 0x3fff) : 0;
    if (cmd) { memcpy(input,&cmd,4); if (size>4) memcpy(input+4,value,size-4); }
    wr=(struct bf_binder_write_read){size,0,(uintptr_t)input,read_result?sizeof(output):0,0,(uintptr_t)output};
    return ioctl(fd,BF_BINDER_WRITE_READ,&wr);
}
static int contains(uint32_t wanted, void* value) {
    for (size_t off=0; off+4<=wr.read_consumed;) {
        uint32_t cmd; memcpy(&cmd,output+off,4); off+=4;
        size_t size=(cmd>>16)&0x3fff; if(size>wr.read_consumed-off)return 0;
        if(cmd==wanted) {if(value&&size)memcpy(value,output+off,size);return 1;}off+=size;
    }return 0;
}
static int free_buffer(int fd, uint64_t buffer) {return send_command(fd,BF_BC_FREE_BUFFER,&buffer,0);}
static int receive_transaction(int fd, struct bf_binder_transaction* tx) {
    for (int i=0;i<8;++i) {
        if (send_command(fd,0,0,1)) return -1;
        if (contains(BF_BR_TRANSACTION,tx)) return 0;
    }
    return -1;
}
struct pool_result {int fd, registered, extra, exited;};
static void* pool_worker(void* argument) {
    struct pool_result* result=argument;
    unsigned char input[4];uint32_t cmd=BF_BC_REGISTER_LOOPER;memcpy(input,&cmd,4);
    struct bf_binder_write_read request={4,0,(uintptr_t)input,0,0,0};
    result->registered=ioctl(result->fd,BF_BINDER_WRITE_READ,&request);
    request.write_consumed=0;result->extra=ioctl(result->fd,BF_BINDER_WRITE_READ,&request);
    result->exited=ioctl(result->fd,BF_BINDER_THREAD_EXIT,0);return 0;
}
struct death_wait { int fd; uint32_t handle; int result; uint64_t cookie; };
static void* death_worker(void* argument) {
    struct death_wait* state=argument;
    unsigned char input[12],out[512];uint32_t cmd=BF_BC_ENTER_LOOPER;
    memcpy(input,&cmd,4);cmd=BF_BC_ACQUIRE;memcpy(input+4,&cmd,4);memcpy(input+8,&state->handle,4);
    struct bf_binder_write_read request={12,0,(uintptr_t)input,sizeof(out),0,(uintptr_t)out};
    for (;;) {
        state->result=ioctl(state->fd,BF_BINDER_WRITE_READ,&request);
        if(state->result)return 0;
        for(size_t at=0;at+4<=request.read_consumed;) {
            memcpy(&cmd,out+at,4);
            if(cmd==BF_BR_DEAD_BINDER){memcpy(&state->cookie,out+at+4,8);return 0;}
            at+=4+((cmd>>16)&0x3fff);
        }
        request.write_size=request.write_consumed=request.read_consumed=0;
    }
}
static int reject(int fd, struct bf_binder_transaction_sg* sg, int expected) {
    struct bf_binder_error error;
    return send_command(fd,BF_BC_TRANSACTION_SG,sg,1)==0&&contains(BF_BR_FAILED_REPLY,0)&&
        ioctl(fd,BF_BINDER_GET_EXTENDED_ERROR,&error)==0&&error.param==-expected;
}
struct async_reader { int fd, status, error; };
static void* async_reader(void* argument) {
    struct async_reader* state=argument;
    if (send_command(state->fd,BF_BC_ENTER_LOOPER,0,0)) {state->status=99;return 0;}
    state->status=send_command(state->fd,0,0,1);state->error=errno;
    send_command(state->fd,BF_BC_EXIT_LOOPER,0,0);
    return 0;
}
static int asynchronous_ordering(void) {
    int server=open("/dev/vndbinder",O_RDWR|O_NONBLOCK),client=open("/dev/vndbinder",O_RDWR|O_NONBLOCK);
    CHECK(server>=0&&client>=0);
    void* server_arena=mmap(0,65536,PROT_READ,MAP_PRIVATE,server,0);
    void* client_arena=mmap(0,65536,PROT_READ,MAP_PRIVATE,client,0);
    CHECK(server_arena!=MAP_FAILED&&client_arena!=MAP_FAILED);
    CHECK(ioctl(server,BF_BINDER_SET_CONTEXT_MGR,0)==0);
    uint32_t limit=0;CHECK(ioctl(server,BF_BINDER_SET_MAX_THREADS,&limit)==0);
    CHECK(send_command(server,BF_BC_ENTER_LOOPER,0,0)==0);
    struct bf_binder_transaction tx={0};tx.flags=BF_TF_ONE_WAY;tx.code=41;
    CHECK(send_command(client,BF_BC_TRANSACTION,&tx,0)==0);
    tx.code=42;CHECK(send_command(client,BF_BC_TRANSACTION,&tx,0)==0);
    CHECK(send_command(server,0,0,1)==0&&contains(BF_BR_TRANSACTION,&tx)&&tx.code==41);
    uint64_t first=tx.buffer;
    // A second looper must not execute the next call on this Binder object
    // while the first call's buffer is held, even though the sender returned.
    struct async_reader state={server,99,0};pthread_t reader;
    CHECK(!pthread_create(&reader,0,async_reader,&state)&&!pthread_join(reader,0));
    CHECK(state.status==-1&&state.error==EAGAIN);
    // Synchronous work remains independently dispatchable on the same node.
    tx=(struct bf_binder_transaction){0};tx.code=43;
    CHECK(send_command(client,BF_BC_TRANSACTION,&tx,0)==0);
    CHECK(send_command(server,0,0,1)==0&&contains(BF_BR_TRANSACTION,&tx)&&tx.code==43);
    CHECK(free_buffer(server,tx.buffer)==0);
    struct bf_flat_binder objects[2]={{BF_BINDER_TYPE_BINDER,0,0x7711,0x9911},
                                    {BF_BINDER_TYPE_BINDER,0,0x7722,0x9922}};
    uint64_t offsets[2]={0,sizeof(objects[0])};
    tx=(struct bf_binder_transaction){0};tx.buffer=(uintptr_t)objects;tx.data_size=sizeof(objects);
    tx.offsets=(uintptr_t)offsets;tx.offsets_size=sizeof(offsets);
    CHECK(send_command(server,BF_BC_REPLY,&tx,0)==0);
    CHECK(send_command(client,0,0,1)==0&&contains(BF_BR_REPLY,&tx));
    struct bf_flat_binder handles[2];memcpy(handles,(void*)(uintptr_t)tx.buffer,sizeof(handles));
    CHECK(handles[0].type==BF_BINDER_TYPE_HANDLE&&handles[1].type==BF_BINDER_TYPE_HANDLE);
    uint32_t a=handles[0].binder,b=handles[1].binder;
    CHECK(send_command(client,BF_BC_ACQUIRE,&a,0)==0&&send_command(client,BF_BC_ACQUIRE,&b,0)==0);
    CHECK(free_buffer(client,tx.buffer)==0);
    // Unrelated Binder objects in the same process must remain concurrent.
    tx=(struct bf_binder_transaction){0};tx.target=a;tx.flags=BF_TF_ONE_WAY;tx.code=44;
    CHECK(send_command(client,BF_BC_TRANSACTION,&tx,0)==0);
    tx.code=45;CHECK(send_command(client,BF_BC_TRANSACTION,&tx,0)==0);
    tx.target=b;tx.code=46;CHECK(send_command(client,BF_BC_TRANSACTION,&tx,0)==0);
    CHECK(receive_transaction(server,&tx)==0&&tx.code==44);uint64_t a_buffer=tx.buffer;
    CHECK(receive_transaction(server,&tx)==0&&tx.code==46&&free_buffer(server,tx.buffer)==0);
    CHECK(send_command(server,0,0,1)==-1&&errno==EAGAIN);
    CHECK(free_buffer(server,a_buffer)==0);
    CHECK(receive_transaction(server,&tx)==0&&tx.code==45&&free_buffer(server,tx.buffer)==0);
    CHECK(free_buffer(server,first)==0);
    CHECK(send_command(server,0,0,1)==0&&contains(BF_BR_TRANSACTION,&tx)&&tx.code==42);
    CHECK(free_buffer(server,tx.buffer)==0);
    CHECK(send_command(server,0,0,1)==-1&&errno==EAGAIN);
    CHECK(munmap(server_arena,65536)==0&&munmap(client_arena,65536)==0);
    CHECK(close(server)==0&&close(client)==0);
    return 0;
}
// A synchronous callback made while serving a call goes to the thread waiting
// for that call's reply, as Linux's transaction stack routes it. The client
// thread is no looper, so only work aimed at that thread can reach it.
static int nested_callback(void) {
    int server=open("/dev/vndbinder",O_RDWR|O_NONBLOCK),client=open("/dev/vndbinder",O_RDWR|O_NONBLOCK);
    CHECK(server>=0&&client>=0);
    void* server_arena=mmap(0,65536,PROT_READ,MAP_PRIVATE,server,0);
    void* client_arena=mmap(0,65536,PROT_READ,MAP_PRIVATE,client,0);
    CHECK(server_arena!=MAP_FAILED&&client_arena!=MAP_FAILED);
    CHECK(ioctl(server,BF_BINDER_SET_CONTEXT_MGR,0)==0);
    CHECK(send_command(server,BF_BC_ENTER_LOOPER,0,0)==0);
    struct bf_flat_binder callback={BF_BINDER_TYPE_BINDER,0,0x5511,0x6611};
    uint64_t zero=0;
    struct bf_binder_transaction tx={0};tx.code=51;tx.buffer=(uintptr_t)&callback;tx.data_size=sizeof(callback);
    tx.offsets=(uintptr_t)&zero;tx.offsets_size=8;
    CHECK(send_command(client,BF_BC_TRANSACTION,&tx,1)==0&&contains(BF_BR_TRANSACTION_COMPLETE,0));
    CHECK(send_command(server,0,0,1)==0&&contains(BF_BR_TRANSACTION,&tx)&&tx.code==51);
    uint64_t call=tx.buffer;
    struct bf_flat_binder handle;memcpy(&handle,(void*)(uintptr_t)call,sizeof(handle));
    CHECK(handle.type==BF_BINDER_TYPE_HANDLE);
    // One-way work has no sender thread: it waits for the client's pool.
    struct bf_binder_transaction nested={0};nested.target=handle.binder;nested.flags=BF_TF_ONE_WAY;nested.code=52;
    CHECK(send_command(server,BF_BC_TRANSACTION,&nested,0)==0);
    CHECK(send_command(client,0,0,1)==-1&&errno==EAGAIN);
    nested.flags=0;nested.code=53;
    CHECK(send_command(server,BF_BC_TRANSACTION,&nested,0)==0);
    CHECK(send_command(client,0,0,1)==0&&contains(BF_BR_TRANSACTION,&tx)&&tx.code==53&&tx.cookie==0x6611);
    CHECK(free_buffer(client,tx.buffer)==0);
    struct bf_binder_transaction reply={0};
    CHECK(send_command(client,BF_BC_REPLY,&reply,0)==0);
    CHECK(send_command(server,0,0,1)==0&&contains(BF_BR_REPLY,&tx)&&free_buffer(server,tx.buffer)==0);
    // The server still serves the first call; its reply ends the client's wait.
    CHECK(send_command(server,BF_BC_REPLY,&reply,0)==0);
    CHECK(send_command(client,0,0,1)==0&&contains(BF_BR_REPLY,&tx)&&free_buffer(client,tx.buffer)==0);
    CHECK(free_buffer(server,call)==0);
    CHECK(munmap(server_arena,65536)==0&&munmap(client_arena,65536)==0);
    CHECK(close(server)==0&&close(client)==0);
    return 0;
}
// A pool thread that waits for the answer to its own call gets that answer next, not other work of its process, as Linux's
// binder_available_for_proc_work_ilocked has it. Calls it made for such work would take the answers of each other.
static int waiting_pool_thread(void) {
    int server=open("/dev/vndbinder",O_RDWR|O_NONBLOCK),client=open("/dev/vndbinder",O_RDWR|O_NONBLOCK);
    CHECK(server>=0&&client>=0);
    void* server_arena=mmap(0,65536,PROT_READ,MAP_PRIVATE,server,0);
    void* client_arena=mmap(0,65536,PROT_READ,MAP_PRIVATE,client,0);
    CHECK(server_arena!=MAP_FAILED&&client_arena!=MAP_FAILED);
    CHECK(ioctl(server,BF_BINDER_SET_CONTEXT_MGR,0)==0);
    CHECK(send_command(server,BF_BC_ENTER_LOOPER,0,0)==0&&send_command(client,BF_BC_ENTER_LOOPER,0,0)==0);
    struct bf_flat_binder object={BF_BINDER_TYPE_BINDER,0,0x5511,0x6611},handle;
    uint64_t zero=0;
    struct bf_binder_transaction tx={0},work={0},reply={0};
    tx.code=61;tx.buffer=(uintptr_t)&object;tx.data_size=sizeof(object);tx.offsets=(uintptr_t)&zero;tx.offsets_size=8;
    CHECK(send_command(client,BF_BC_TRANSACTION,&tx,1)==0&&contains(BF_BR_TRANSACTION_COMPLETE,0));
    CHECK(send_command(server,0,0,1)==0&&contains(BF_BR_TRANSACTION,&tx)&&tx.code==61);
    uint64_t call=tx.buffer;
    memcpy(&handle,(void*)(uintptr_t)call,sizeof(handle));
    work.target=handle.binder;work.flags=BF_TF_ONE_WAY;work.code=62;
    CHECK(send_command(server,BF_BC_TRANSACTION,&work,0)==0);
    CHECK(send_command(client,0,0,1)==-1&&errno==EAGAIN);
    CHECK(send_command(server,BF_BC_REPLY,&reply,0)==0);
    CHECK(send_command(client,0,0,1)==0&&contains(BF_BR_REPLY,&tx)&&!contains(BF_BR_TRANSACTION,0));
    CHECK(free_buffer(client,tx.buffer)==0);
    CHECK(send_command(client,0,0,1)==0&&contains(BF_BR_TRANSACTION,&tx)&&tx.code==62);
    CHECK(free_buffer(client,tx.buffer)==0&&free_buffer(server,call)==0);
    CHECK(munmap(server_arena,65536)==0&&munmap(client_arena,65536)==0);
    CHECK(close(server)==0&&close(client)==0);
    return 0;
}
int main(void) {
    CHECK(asynchronous_ordering()==0);
    CHECK(nested_callback()==0);
    CHECK(waiting_pool_thread()==0);
    CHECK(sizeof(struct bf_binder_handle_cookie)==12&&sizeof(struct bf_binder_transaction_sg)==72);
    int manager=open("/dev/hwbinder",O_RDWR|O_NONBLOCK),service=open("/dev/hwbinder",O_RDWR|O_NONBLOCK);
    CHECK(manager>=0&&service>=0);
    void* arena=mmap(0,65536,PROT_READ,MAP_PRIVATE,manager,0);
    void* source_arena=mmap(0,65536,PROT_READ,MAP_PRIVATE,service,0);
    CHECK(arena!=MAP_FAILED&&source_arena!=MAP_FAILED);
    CHECK(ioctl(manager,BF_BINDER_SET_CONTEXT_MGR,0)==0);
    uint32_t max_threads=1;CHECK(ioctl(manager,BF_BINDER_SET_MAX_THREADS,&max_threads)==0);
    CHECK(send_command(manager,BF_BC_ENTER_LOOPER,0,0)==0);
    struct bf_flat_binder object={BF_BINDER_TYPE_BINDER,0,0x112233,0x445566};
    uint64_t zero=0;
    struct bf_binder_transaction tx={0};tx.flags=BF_TF_ONE_WAY;tx.data_size=sizeof(object);tx.buffer=(uintptr_t)&object;
    tx.offsets_size=8;tx.offsets=(uintptr_t)&zero;
    CHECK(send_command(service,BF_BC_TRANSACTION,&tx,0)==0);
    CHECK(send_command(manager,0,0,1)==0&&contains(BF_BR_TRANSACTION,&tx)&&contains(BF_BR_SPAWN_LOOPER,0));
    struct bf_flat_binder received;memcpy(&received,(void*)(uintptr_t)tx.buffer,sizeof(received));
    uint32_t handle=received.binder;CHECK(received.type==BF_BINDER_TYPE_HANDLE);
    CHECK(send_command(manager,BF_BC_ACQUIRE,&handle,0)==0&&free_buffer(manager,tx.buffer)==0);
    struct bf_binder_handle_cookie death={handle,0x1122334455667788ull};
    CHECK(send_command(manager,BF_BC_REQUEST_DEATH_NOTIFICATION,&death,0)==0);
    CHECK(send_command(manager,BF_BC_REQUEST_DEATH_NOTIFICATION,&death,0)==-1&&errno==EINVAL);
    CHECK(send_command(manager,BF_BC_CLEAR_DEATH_NOTIFICATION,&death,1)==0&&contains(BF_BR_CLEAR_DEATH_NOTIFICATION_DONE,&zero)&&zero==death.cookie);
    struct pool_result pool={manager,99,99,99};pthread_t thread;
    CHECK(!pthread_create(&thread,0,pool_worker,&pool)&&!pthread_join(thread,0));
    CHECK(pool.registered==0&&pool.extra==-1&&pool.exited==0);
    CHECK(!pthread_create(&thread,0,pool_worker,&pool)&&!pthread_join(thread,0));
    CHECK(pool.registered==-1&&pool.extra==-1&&pool.exited==0);
    // Nested pointers precede the FD-array fixup, as required by the driver.
    int file=memfd_create("binder-scatter",MFD_CLOEXEC);CHECK(file>=0&&write(file,"asgard!",8)==8);
    char child[]="scatter";
    struct {uint64_t pointer;int32_t files[2];uint64_t tag;} root={(uintptr_t)child,{file,file},0xabcdef};
    struct {struct bf_binder_buffer root,child;struct bf_binder_fd_array files;} objects={
        {BF_BINDER_TYPE_PTR,0,(uintptr_t)&root,sizeof(root),0,0},
        {BF_BINDER_TYPE_PTR,BF_BINDER_BUFFER_FLAG_HAS_PARENT,(uintptr_t)child,sizeof(child),0,0},
        {BF_BINDER_TYPE_FDA,0,2,0,8}};
    uint64_t offsets[]={0,sizeof(struct bf_binder_buffer),2*sizeof(struct bf_binder_buffer)};
    struct bf_binder_transaction_sg sg={0};sg.buffers_size=sizeof(root)+sizeof(child);
    sg.transaction.flags=BF_TF_ONE_WAY;sg.transaction.buffer=(uintptr_t)&objects;sg.transaction.data_size=sizeof(objects);
    sg.transaction.offsets=(uintptr_t)offsets;sg.transaction.offsets_size=sizeof(offsets);
    CHECK(send_command(service,BF_BC_TRANSACTION_SG,&sg,1)==0&&contains(BF_BR_TRANSACTION_COMPLETE,0));
    CHECK(send_command(manager,0,0,1)==0&&contains(BF_BR_TRANSACTION,&tx)&&contains(BF_BR_SPAWN_LOOPER,0));
    typeof(objects) copied;memcpy(&copied,(void*)(uintptr_t)tx.buffer,sizeof(copied));
    typeof(root)* actual=(void*)(uintptr_t)copied.root.buffer;
    CHECK(copied.root.buffer>=(uintptr_t)arena&&copied.root.buffer+sizeof(root)<=(uintptr_t)arena+65536);
    CHECK(copied.child.buffer==actual->pointer&&!memcmp((void*)(uintptr_t)actual->pointer,child,sizeof(child))&&actual->tag==root.tag);
    int fd1=actual->files[0],fd2=actual->files[1];char text[8];
    CHECK(fd1!=fd2&&pread(fd1,text,8,0)==8&&!memcmp(text,"asgard!",8)&&pread(fd2,text,8,0)==8);
    CHECK(free_buffer(manager,tx.buffer)==0&&fcntl(fd1,F_GETFD)==-1&&errno==EBADF);
    CHECK(fcntl(fd2,F_GETFD)==-1&&errno==EBADF&&fcntl(file,F_GETFD)>=0);
    objects.files.parent_offset=0;CHECK(reject(service,&sg,EINVAL));objects.files.parent_offset=8;
    objects.child.parent=1;CHECK(reject(service,&sg,EINVAL));objects.child.parent=0;
    objects.child.parent_offset=1;CHECK(reject(service,&sg,EINVAL));objects.child.parent_offset=0;
    sg.buffers_size-=8;CHECK(reject(service,&sg,EINVAL));sg.buffers_size+=8;
    root.files[1]=0x7fffffff;CHECK(reject(service,&sg,EBADF));root.files[1]=file;
    // SG replies use the caller's FD acceptance flag and have the same lifetime.
    struct bf_binder_transaction call={0};call.flags=BF_TF_ACCEPT_FDS;
    CHECK(send_command(service,BF_BC_TRANSACTION,&call,0)==0);
    CHECK(send_command(manager,0,0,1)==0&&contains(BF_BR_TRANSACTION,&tx)&&free_buffer(manager,tx.buffer)==0);
    sg.transaction.flags=0;
    CHECK(send_command(manager,BF_BC_REPLY_SG,&sg,0)==0);
    CHECK(send_command(service,0,0,1)==0&&contains(BF_BR_REPLY,&tx));
    memcpy(&copied,(void*)(uintptr_t)tx.buffer,sizeof(copied));actual=(void*)(uintptr_t)copied.root.buffer;
    fd1=actual->files[0];CHECK(pread(fd1,text,8,0)==8&&!memcmp(text,"asgard!",8));
    CHECK(free_buffer(service,tx.buffer)==0&&fcntl(fd1,F_GETFD)==-1&&errno==EBADF);
    // Clearing a queued death must wait for delivery and acknowledgement.
    CHECK(send_command(manager,BF_BC_REQUEST_DEATH_NOTIFICATION,&death,0)==0);
    int flags=fcntl(manager,F_GETFL);CHECK(fcntl(manager,F_SETFL,flags&~O_NONBLOCK)==0);
    struct death_wait waiting={manager,handle,99,0};
    CHECK(!pthread_create(&thread,0,death_worker,&waiting));
    usleep(20000);CHECK(close(service)==0);
    CHECK(!pthread_join(thread,0)&&waiting.result==0&&waiting.cookie==death.cookie);
    CHECK(fcntl(manager,F_SETFL,flags)==0);
    CHECK(send_command(manager,BF_BC_CLEAR_DEATH_NOTIFICATION,&death,0)==0);
    zero=waiting.cookie;
    CHECK(send_command(manager,BF_BC_DEAD_BINDER_DONE,&zero,1)==0&&contains(BF_BR_CLEAR_DEATH_NOTIFICATION_DONE,&zero));
    CHECK(send_command(manager,BF_BC_DEAD_BINDER_DONE,&zero,0)==-1&&errno==EINVAL);
    // A new subscription to an already dead handle is delivered immediately.
    ++death.cookie;CHECK(send_command(manager,BF_BC_REQUEST_DEATH_NOTIFICATION,&death,1)==0&&contains(BF_BR_DEAD_BINDER,&zero)&&zero==death.cookie);
    CHECK(send_command(manager,BF_BC_DEAD_BINDER_DONE,&zero,0)==0);
    CHECK(send_command(manager,BF_BC_CLEAR_DEATH_NOTIFICATION,&death,1)==0&&contains(BF_BR_CLEAR_DEATH_NOTIFICATION_DONE,&zero));
    ++death.cookie;CHECK(send_command(manager,BF_BC_REQUEST_DEATH_NOTIFICATION,&death,0)==0);
    CHECK(send_command(manager,BF_BC_CLEAR_DEATH_NOTIFICATION,&death,0)==0);
    CHECK(send_command(manager,0,0,1)==0&&contains(BF_BR_DEAD_BINDER,&zero)&&zero==death.cookie&&!contains(BF_BR_CLEAR_DEATH_NOTIFICATION_DONE,0));
    CHECK(send_command(manager,BF_BC_DEAD_BINDER_DONE,&zero,1)==0&&contains(BF_BR_CLEAR_DEATH_NOTIFICATION_DONE,&zero));
    ++death.cookie;CHECK(send_command(manager,BF_BC_REQUEST_DEATH_NOTIFICATION,&death,0)==0);
    CHECK(send_command(manager,BF_BC_RELEASE,&handle,0)==0);
    CHECK(send_command(manager,BF_BC_RELEASE,&handle,0)==0);
    CHECK(send_command(manager,0,0,1)==0&&!contains(BF_BR_DEAD_BINDER,0));
    // Handle zero refers to a guest context manager and supports death too.
    int observer=open("/dev/hwbinder",O_RDWR|O_NONBLOCK);CHECK(observer>=0);
    CHECK(send_command(observer,BF_BC_ENTER_LOOPER,0,0)==0);
    max_threads=0;CHECK(ioctl(observer,BF_BINDER_SET_MAX_THREADS,&max_threads)==0);
    death=(struct bf_binder_handle_cookie){0,0x123456789abc};
    CHECK(send_command(observer,BF_BC_REQUEST_DEATH_NOTIFICATION,&death,0)==0);
    CHECK(close(manager)==0);
    CHECK(send_command(observer,0,0,1)==0&&contains(BF_BR_DEAD_BINDER,&zero)&&zero==death.cookie&&!contains(BF_BR_SPAWN_LOOPER,0));
    close(observer);close(file);munmap(arena,65536);munmap(source_arena,65536);
    printf("android_binder_features: %d checks passed\n",checks);return 0;
}
