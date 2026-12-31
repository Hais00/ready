// SPDX-License-Identifier: GPL-3.0-only
// xcrun clang -arch arm64 -std=gnu11 -O2 Tests/NativeBench/TransportTests.c \
//   NativeEmbedding/ReadyNativeShare.c NativeEmbedding/ReadyNativeTrack.c -o "$scratch/transport" && "$scratch/transport"
// Uses the normal guest exchange path with a private test peer and no GPU.
#include <assert.h>
#include "../../NativeEmbedding/ReadyNativeTransport.c"

static void *readBuffer(void *context)
{
    size_t size = 1u << 20;
    uint8_t *bytes = malloc(size);
    assert(bytes);
    bool ok = RNMReadBuffer(1,0,bytes,size);
    if (context) {
        assert(ok && bytes[0] == 17 && bytes[size - 1] == 17);
    } else {
        assert(!ok && strstr(RNMError(),"interrupted"));
    }
    free(bytes);
    return NULL;
}

static void *sendLibrary(void *context)
{
    size_t amount = 1u << 20;
    uint8_t *bytes = malloc(amount);
    assert(bytes);
    memset(bytes,24,amount);
    uint64_t id = RNMCreateLibrary(bytes,amount);
    assert(id == (context ? 2 : 0));
    free(bytes);
    return NULL;
}

static Request readRequest(int fd)
{
    Request req;
    assert(transfer(fd,&req,sizeof(req),false));
    assert(req.magic == kWire);
    return req;
}

static void sendReply(int fd, uint64_t value, uint64_t length)
{
    Reply reply = {.magic=kWire,.value=value,.bytes=length};
    assert(transfer(fd,&reply,sizeof(reply),true));
    uint8_t chunk[8192];
    memset(chunk,17,sizeof(chunk));
    for (uint64_t left = length; left; left -= sizeof(chunk))
        assert(transfer(fd,chunk,sizeof(chunk),true));
}

int main(void)
{
    alarm(15);
    int pair[2];
    assert(socketpair(AF_UNIX,SOCK_STREAM,0,pair) == 0);
    int fd = pair[0], peer = pair[1], on = 1, small = 8192;
    assert(setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&on,sizeof(on)) == 0);
    assert(setsockopt(fd,SOL_SOCKET,SO_SNDBUF,&small,sizeof(small)) == 0);
    assert(setsockopt(peer,SOL_SOCKET,SO_SNDBUF,&small,sizeof(small)) == 0);
    atomic_store(&channel,fd);

    pthread_t reader, writer;
    assert(pthread_create(&reader,NULL,readBuffer,&on) == 0);
    Request read = readRequest(peer);
    assert(read.op == kRead);

    // A real ring notification can be issued while a previous synchronous
    // request still waits for its reply. The test game thread gets no reply.
    ring = mmap(NULL,kRingPrefix + kRingSize,PROT_READ | PROT_WRITE,
                MAP_SHARED | MAP_ANON,-1,0);
    assert(ring != MAP_FAILED);
    deferredSupported = true;
    RNMCommand cmd = {0};
    assert(RNMSubmitDeferred(&cmd,1,NULL,0));
    RingNotice notice;
    assert(transfer(peer,&notice,sizeof(notice),false));
    assert(notice.magic == kRingMagic && notice.posted == 1 &&
           notice.bytes == sizeof(Request) + sizeof(cmd));
    Request submission;
    memcpy(&submission,ring->data,sizeof(submission));
    assert(submission.op == kSubmit && submission.args[1] == 1);
    atomic_store(&ring->consumed,notice.bytes);
    unmapRing();

    // The full-duplex stream can carry a reply while the next writer exceeds
    // the socket send buffer. FIFO tickets keep each reply with its requester.
    assert(pthread_create(&writer,NULL,sendLibrary,&on) == 0);
    Request library = readRequest(peer);
    assert(library.op == kLibrary && library.bytes == 1u << 20);
    sendReply(peer,0,1u << 20);
    uint8_t chunk[8192];
    for (size_t read = 0; read < library.bytes; read += sizeof(chunk)) {
        assert(transfer(peer,chunk,sizeof(chunk),false));
        assert(chunk[0] == 24);
    }
    sendReply(peer,2,0);
    assert(pthread_join(reader,NULL) == 0 && pthread_join(writer,NULL) == 0);

    // Close with ordered readers pending and a writer blocked by backpressure.
    assert(pthread_create(&reader,NULL,readBuffer,NULL) == 0);
    assert(readRequest(peer).op == kRead);
    assert(pthread_create(&writer,NULL,sendLibrary,NULL) == 0);
    assert(readRequest(peer).op == kLibrary);
    close(peer);
    assert(pthread_join(reader,NULL) == 0 && pthread_join(writer,NULL) == 0);
    assert(!RNMConnected() && fcntl(fd,F_GETFD) == -1 && errno == EBADF);
    puts("Native transport: posted ring, concurrent FIFO replies, backpressure and disconnect passed.");
}
