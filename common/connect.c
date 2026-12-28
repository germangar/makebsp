#include "connect.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#endif

// NetRadiant's l_net receives frames with MAX_NETMESSAGE (1024) including the
// 4-byte length header and the terminating NUL. Larger frames make it drop the
// monitoring connection. Keep every frame at or below this payload size.
#define BROADCAST_MAX_PAYLOAD 1020

static int broadcastSocket = -1;
static time_t lastBroadcastTime = 0;
static int bufferedDots = 0;

#ifdef _WIN32
static volatile LONG broadcastLock = 0;

static void Broadcast_Lock(void)
{
    while (InterlockedCompareExchange(&broadcastLock, 1, 0) != 0)
        SwitchToThread();
}

static void Broadcast_Unlock(void)
{
    InterlockedExchange(&broadcastLock, 0);
}
#else
static pthread_mutex_t broadcastLock = PTHREAD_MUTEX_INITIALIZER;

static void Broadcast_Lock(void)
{
    pthread_mutex_lock(&broadcastLock);
}

static void Broadcast_Unlock(void)
{
    pthread_mutex_unlock(&broadcastLock);
}
#endif

static void Broadcast_CloseSocket(int s)
{
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

static void Broadcast_SetNonBlocking(int s)
{
#ifdef _WIN32
    u_long one = 1;
    ioctlsocket(s, FIONBIO, &one);
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags >= 0)
        fcntl(s, F_SETFL, flags | O_NONBLOCK);
#endif
}

// Best-effort send. Returns 1 on complete send, 0 if the peer's receive buffer
// is temporarily full (message dropped), -1 on error/partial write (the stream
// framing is no longer trustworthy, so the connection must be closed).
static int Broadcast_SendRaw(int s, const char *data, int total)
{
    int sent = send(s, data, total, 0);

    if (sent == total)
        return 1;

    if (sent < 0)
    {
#ifdef _WIN32
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK || err == WSAENOBUFS)
            return 0;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS)
            return 0;
#endif
    }

    return -1;
}

static void Broadcast_CloseLocked(void)
{
    int s = broadcastSocket;
    if (s < 0)
        return;

    // Send closing tag (best effort)
    const char *closeStr = "</q3map_feedback>";
    int len = (int)strlen(closeStr) + 1;
    char outBuffer[256];
    memcpy(outBuffer, &len, 4);
    memcpy(outBuffer + 4, closeStr, len);
    Broadcast_SendRaw(s, outBuffer, len + 4);

    // The socket is non-blocking: drain whatever the peer already sent without
    // ever waiting for it, then close. This cannot stall a compile at exit.
#ifdef _WIN32
    shutdown(s, SD_SEND);
#else
    shutdown(s, SHUT_WR);
#endif
    char discardBuf[256];
    for (int i = 0; i < 16; i++)
    {
        if (recv(s, discardBuf, sizeof(discardBuf), 0) <= 0)
            break;
    }
    Broadcast_CloseSocket(s);

    broadcastSocket = -1;
    bufferedDots = 0;
    lastBroadcastTime = 0;
}

static void Broadcast_SendTextLocked(int level, const char *msg)
{
    if (broadcastSocket < 0 || !msg)
        return;

    lastBroadcastTime = time(NULL);

    char buffer[2048];
    char safeMsg[1024];

    int prefixLen = snprintf(buffer, sizeof(buffer), "<message level=\"%d\">", level);
    if (prefixLen < 0)
        prefixLen = 0;
    const char *suffix = "</message>";
    int suffixLen = (int)strlen(suffix);

    int maxContent = BROADCAST_MAX_PAYLOAD - prefixLen - suffixLen - 1; // reserve NUL
    if (maxContent < 0)
        maxContent = 0;
    if (maxContent > (int)sizeof(safeMsg) - 1)
        maxContent = (int)sizeof(safeMsg) - 1;

    // Convert angle brackets/ampersands to keep the XML stream well formed.
    int j = 0;
    for (int i = 0; msg[i]; i++)
    {
        const char *entity = NULL;
        if (msg[i] == '<')
            entity = "&lt;";
        else if (msg[i] == '>')
            entity = "&gt;";
        else if (msg[i] == '&')
            entity = "&amp;";

        if (entity)
        {
            int elen = (int)strlen(entity);
            if (j + elen > maxContent)
                break;
            memcpy(safeMsg + j, entity, elen);
            j += elen;
        }
        else
        {
            if (j + 1 > maxContent)
                break;
            safeMsg[j++] = msg[i];
        }
    }
    safeMsg[j] = '\0';

    memcpy(buffer + prefixLen, safeMsg, j);
    memcpy(buffer + prefixLen + j, suffix, suffixLen);
    buffer[prefixLen + j + suffixLen] = '\0';

    int len = prefixLen + j + suffixLen + 1;
    char outBuffer[1024 + 16];
    memcpy(outBuffer, &len, 4);
    memcpy(outBuffer + 4, buffer, len);

    int result = Broadcast_SendRaw(broadcastSocket, outBuffer, len + 4);
    if (result < 0)
        Broadcast_CloseLocked();
    // result == 0: message dropped because the monitor is not draining; never
    // block the compiler on the editor's UI thread.
}

static void Broadcast_FlushDotsLocked(int level)
{
    if (bufferedDots <= 0)
        return;

    int count = bufferedDots;
    bufferedDots = 0;
    if (broadcastSocket < 0)
        return;

    if (count > 32)
        count = 32;
    char dotBuf[64];
    memset(dotBuf, '.', count);
    dotBuf[count] = '\0';
    Broadcast_SendTextLocked(level, dotBuf);
}

int Broadcast_IsConnected(void) {
    return broadcastSocket >= 0;
}

void Broadcast_Setup(const char *dest) {
    char address[256];
    char *colon;
    int port = 39000;
    struct sockaddr_in server;

    if (!dest || !dest[0]) return;

    Broadcast_Lock();
    if (broadcastSocket >= 0) {
        Broadcast_Unlock();
        return;
    }

    strncpy(address, dest, sizeof(address) - 1);
    address[sizeof(address) - 1] = '\0';

    colon = strchr(address, ':');
    if (colon) {
        *colon = '\0';
        port = atoi(colon + 1);
    }

#ifdef _WIN32
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        Broadcast_Unlock();
        return;
    }
#endif

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        Broadcast_Unlock();
        return;
    }

    memset(&server, 0, sizeof(server));
    server.sin_family = AF_INET;
    server.sin_addr.s_addr = inet_addr(address);
    server.sin_port = htons(port);

    if (connect(s, (struct sockaddr *)&server, sizeof(server)) < 0) {
        Broadcast_CloseSocket(s);
        Broadcast_Unlock();
        return;
    }

    Broadcast_SetNonBlocking(s);

    // Send init string
    const char *initStr = "<?xml version=\"1.0\"?><q3map_feedback version=\"1\">";
    int len = (int)strlen(initStr) + 1;
    char outBuffer[256];
    memcpy(outBuffer, &len, 4);
    memcpy(outBuffer + 4, initStr, len);
    if (Broadcast_SendRaw(s, outBuffer, len + 4) != 1) {
        Broadcast_CloseSocket(s);
        Broadcast_Unlock();
        return;
    }

    broadcastSocket = s;
    lastBroadcastTime = time(NULL);
    bufferedDots = 0;
    Broadcast_Unlock();
}

void Broadcast_Print(int level, const char *msg) {
    if (!msg) return;

    Broadcast_Lock();
    if (broadcastSocket >= 0) {
        if (strcmp(msg, ".") == 0) {
            bufferedDots++;
            if (bufferedDots >= 32)
                Broadcast_FlushDotsLocked(level);
        } else {
            Broadcast_FlushDotsLocked(level);
            Broadcast_SendTextLocked(level, msg);
        }
    }
    Broadcast_Unlock();
}

void Broadcast_Shutdown(void) {
    Broadcast_Lock();
    if (broadcastSocket >= 0)
        Broadcast_FlushDotsLocked(1);
    Broadcast_CloseLocked();
    Broadcast_Unlock();
}

void Broadcast_KeepAlive(void) {
    Broadcast_Lock();
    if (broadcastSocket >= 0 && time(NULL) - lastBroadcastTime >= 3) {
        if (bufferedDots > 0)
            Broadcast_FlushDotsLocked(1);
        else
            Broadcast_SendTextLocked(1, "");
    }
    Broadcast_Unlock();
}
