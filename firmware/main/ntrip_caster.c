#include "ntrip_caster.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include "config.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "status.h"
#include "uart.h"

#define RTCM3_PREAMBLE     0xD3U
#define RTCM3_HEADER_LEN   3U
#define RTCM3_CRC_LEN      3U
#define RTCM3_MAX_PAYLOAD  1023U
#define RTCM3_MAX_FRAME    (RTCM3_HEADER_LEN + RTCM3_MAX_PAYLOAD + RTCM3_CRC_LEN)
#define RTCM3_CRC24Q_POLY  0x1864CFBU

// One queued RTCM3 frame in a client ring: offset/len index into the ring and
// tick is the time the frame was received from UART
typedef struct
{
    uint16_t offset;
    uint16_t len;
    TickType_t tick;
} ntrip_caster_frame_t;

// Each active client owns a ring of the most recent RTCM3 frames. Frames read
// from UART are appended to every client ring immediately. When a client falls
// behind, its oldest frames are dropped so the client always catches up with
// the latest data and the delivery delay never exceeds NTRIP_CASTER_MAX_DELAY_MS.
typedef struct
{
    int fd;
    struct sockaddr_in addr;
    TickType_t start_ticks;
    TickType_t last_progress_ticks;
    TickType_t last_stats_ticks;
    uint32_t stats_sent_bytes;
    uint8_t ring[NTRIP_CASTER_CLIENT_RING_SIZE];
    ntrip_caster_frame_t frames[NTRIP_CASTER_CLIENT_MAX_FRAMES];
    size_t frame_count;
    size_t ring_head;
    size_t ring_tail;
    size_t head_sent;
} ntrip_caster_client_t;

typedef struct
{
    int fd;
    struct sockaddr_in addr;
    TickType_t start_ticks;
    size_t req_len;
    char req_buf[NTRIP_CASTER_REQ_BUF_SIZE];
    bool sending_resp;
    bool is_stream;
    bool is_v2;
    size_t resp_len;
    size_t resp_sent;
    char resp_buf[NTRIP_CASTER_RESP_BUF_SIZE];
} ntrip_pending_client_t;

static const char* TAG = "ntrip_caster";

// Non-blocking TCP listening socket, active streaming clients, and pending handshakes
static int g_listen_fd = -1;
static ntrip_caster_client_t g_clients[NTRIP_CASTER_MAX_CLIENTS];
static ntrip_pending_client_t g_pending_clients[NTRIP_CASTER_MAX_PENDING];

// Task handle and state flags:
// - g_caster_active: requested state (true in BASE mode, false in ROVER/PPP mode)
// - g_caster_running: actual task state, used to synchronize ntrip_caster_stop()
static TaskHandle_t g_caster_task_handle = NULL;
static volatile bool g_caster_active = false;
static volatile bool g_caster_running = false;

// Pre-allocated static buffers for UART2 RTCM3 data and NTRIP HTTP handshakes
static uint8_t g_uart_buf[NTRIP_CASTER_UART_BUF_SIZE];
static uint8_t g_rtcm_buf[NTRIP_CASTER_RTCM_BUF_SIZE];
static size_t g_rtcm_len = 0;
static char g_drain_buf[256];
static char g_str_buf[NTRIP_CASTER_RESP_BUF_SIZE];
static char g_station_id_buf[CFG_VALUE_LENGTH_MAX];

static uint32_t rtcm3_crc24q(const uint8_t* data, size_t len)
{
    uint32_t crc = 0;
    for (size_t i = 0; i < len; i++)
    {
        crc ^= ((uint32_t)data[i] << 16);
        for (uint8_t bit = 0; bit < 8; bit++)
        {
            crc <<= 1;
            if ((crc & 0x1000000U) != 0)
            {
                crc ^= RTCM3_CRC24Q_POLY;
            }
        }
    }
    return crc & 0xFFFFFFU;
}

static void ntrip_caster_reset_client(ntrip_caster_client_t* client)
{
    client->fd = -1;
    memset(&client->addr, 0, sizeof(client->addr));
    client->start_ticks = 0;
    client->last_progress_ticks = 0;
    client->last_stats_ticks = 0;
    client->stats_sent_bytes = 0;
    client->frame_count = 0;
    client->ring_head = 0;
    client->ring_tail = 0;
    client->head_sent = 0;
}

static void ntrip_caster_reset_pending(ntrip_pending_client_t* pending)
{
    pending->fd = -1;
    memset(&pending->addr, 0, sizeof(pending->addr));
    pending->start_ticks = 0;
    pending->req_len = 0;
    pending->sending_resp = false;
    pending->is_stream = false;
    pending->is_v2 = false;
    pending->resp_len = 0;
    pending->resp_sent = 0;
}

static void ntrip_caster_close_client(ntrip_caster_client_t* client)
{
    if (client->fd >= 0)
    {
        close(client->fd);
    }
    ntrip_caster_reset_client(client);
}

static void ntrip_caster_close_pending(ntrip_pending_client_t* pending)
{
    if (pending->fd >= 0)
    {
        close(pending->fd);
    }
    ntrip_caster_reset_pending(pending);
}

static void ntrip_caster_update_status(void)
{
    int32_t count = 0;
    for (size_t i = 0; i < NTRIP_CASTER_MAX_CLIENTS; i++)
    {
        if (g_clients[i].fd >= 0)
        {
            count++;
        }
    }

    // Report connected client count and mark caster status as connected when >= 1 client is streaming
    status_set_int(STT_NTRIP_CONN_COUNT, count);
    status_set_int(STT_NTRIP_SERVER_STATUS, (count > 0) ? CONN_CONNECTED : CONN_DISCONNECTED);
}

static void ntrip_caster_add_sent_bytes(int32_t count)
{
    if (count <= 0)
    {
        return;
    }

    int64_t next = (int64_t)status_get_int(STT_NTRIP_SENT_BYTES) + count;
    status_set_int(STT_NTRIP_SENT_BYTES, (next > INT32_MAX) ? INT32_MAX : (int32_t)next);
}

static void ntrip_caster_close_all_clients(void)
{
    for (size_t i = 0; i < NTRIP_CASTER_MAX_CLIENTS; i++)
    {
        ntrip_caster_close_client(&g_clients[i]);
    }
    for (size_t i = 0; i < NTRIP_CASTER_MAX_PENDING; i++)
    {
        ntrip_caster_close_pending(&g_pending_clients[i]);
    }
    ntrip_caster_update_status();
}

static int ntrip_caster_find_free_client_slot(void)
{
    for (size_t i = 0; i < NTRIP_CASTER_MAX_CLIENTS; i++)
    {
        if (g_clients[i].fd < 0)
        {
            return (int)i;
        }
    }
    return -1;
}

static size_t ntrip_caster_ring_used(const ntrip_caster_client_t* client)
{
    if (client->ring_head >= client->ring_tail)
    {
        return client->ring_head - client->ring_tail;
    }
    return NTRIP_CASTER_CLIENT_RING_SIZE - client->ring_tail + client->ring_head;
}

// Contiguous free space from the write head to the read tail (without wrapping)
static size_t ntrip_caster_ring_free_at_head(const ntrip_caster_client_t* client)
{
    if (client->ring_head >= client->ring_tail)
    {
        return NTRIP_CASTER_CLIENT_RING_SIZE - client->ring_head;
    }
    return client->ring_tail - client->ring_head;
}

static void ntrip_caster_ring_pop(ntrip_caster_client_t* client)
{
    client->ring_tail = (client->ring_tail + client->frames[0].len) % NTRIP_CASTER_CLIENT_RING_SIZE;
    memmove(&client->frames[0], &client->frames[1], (client->frame_count - 1) * sizeof(client->frames[0]));
    client->frame_count--;
    client->head_sent = 0;
}

// Move queued frames to the front of the ring so a new frame always fits
// contiguously at the write head
static void ntrip_caster_ring_compact(ntrip_caster_client_t* client)
{
    if (client->ring_tail == 0)
    {
        return;
    }

    size_t used = ntrip_caster_ring_used(client);
    size_t first = NTRIP_CASTER_CLIENT_RING_SIZE - client->ring_tail;
    if (used <= first)
    {
        memmove(client->ring, client->ring + client->ring_tail, used);
    }
    else
    {
        memmove(client->ring, client->ring + client->ring_tail, first);
        memmove(client->ring + first, client->ring, used - first);
    }

    for (size_t i = 0; i < client->frame_count; i++)
    {
        client->frames[i].offset =
            (uint16_t)((client->frames[i].offset + NTRIP_CASTER_CLIENT_RING_SIZE - client->ring_tail) % NTRIP_CASTER_CLIENT_RING_SIZE);
    }
    client->ring_head = used;
    client->ring_tail = 0;
}

static void ntrip_caster_ring_append(ntrip_caster_client_t* client, const uint8_t* frame, size_t len, TickType_t tick)
{
    if (len == 0 || len > NTRIP_CASTER_CLIENT_RING_SIZE)
    {
        return;
    }

    // Drop the oldest frames when the frame table is full. The 1-second age
    // bound is enforced by the flush path, which runs on every loop pass
    // before the next UART read, so no age check is needed here
    while (client->frame_count >= NTRIP_CASTER_CLIENT_MAX_FRAMES)
    {
        ntrip_caster_ring_pop(client);
    }

    // Make room for the new frame contiguously at the write head: compact the
    // ring first, then drop oldest frames while space is still insufficient
    while (len > ntrip_caster_ring_free_at_head(client))
    {
        ntrip_caster_ring_compact(client);
        if (client->frame_count > 0 && len > ntrip_caster_ring_free_at_head(client))
        {
            ntrip_caster_ring_pop(client);
        }
    }

    memcpy(client->ring + client->ring_head, frame, len);
    client->frames[client->frame_count].offset = (uint16_t)client->ring_head;
    client->frames[client->frame_count].len = (uint16_t)len;
    client->frames[client->frame_count].tick = tick;
    client->frame_count++;
    client->ring_head = (client->ring_head + len) % NTRIP_CASTER_CLIENT_RING_SIZE;
}

static bool ntrip_caster_same_addr(const struct sockaddr_in* a, const struct sockaddr_in* b)
{
    return (a != NULL && b != NULL) ? (a->sin_addr.s_addr == b->sin_addr.s_addr) : false;
}

static bool ntrip_caster_older(TickType_t a, TickType_t b)
{
    return ((int32_t)(a - b)) < 0;
}

// Find the oldest active client from addr (NULL matches any client), or -1.
// A rover such as a DJI drone may open a new connection without closing the
// previous one, so a newer connection from the same IP replaces the oldest one
// instead of exhausting the client table.
static int ntrip_caster_find_oldest_client(const struct sockaddr_in* addr)
{
    int idx = -1;
    for (size_t i = 0; i < NTRIP_CASTER_MAX_CLIENTS; i++)
    {
        if (g_clients[i].fd < 0)
        {
            continue;
        }
        if (addr != NULL && !ntrip_caster_same_addr(addr, &g_clients[i].addr))
        {
            continue;
        }
        if (idx < 0 || ntrip_caster_older(g_clients[i].start_ticks, g_clients[idx].start_ticks))
        {
            idx = (int)i;
        }
    }
    return idx;
}

static int ntrip_caster_find_oldest_pending(const struct sockaddr_in* addr)
{
    int idx = -1;
    for (size_t i = 0; i < NTRIP_CASTER_MAX_PENDING; i++)
    {
        if (g_pending_clients[i].fd < 0 || !ntrip_caster_same_addr(addr, &g_pending_clients[i].addr))
        {
            continue;
        }
        if (idx < 0 || ntrip_caster_older(g_pending_clients[i].start_ticks, g_pending_clients[idx].start_ticks))
        {
            idx = (int)i;
        }
    }
    return idx;
}

static const char* ntrip_caster_station_id(void)
{
    const char* device_id = config_get(CFG_DEVICE_ID);
    if (device_id == NULL || device_id[0] == '\0')
    {
        return NTRIP_CASTER_MOUNTPOINT;
    }

    // STR fields are ';'-separated and records are CRLF-terminated, so strip separators
    // and control characters from the user-controlled device ID to keep the record valid
    size_t out = 0;
    for (size_t i = 0; device_id[i] != '\0' && (out + 1) < sizeof(g_station_id_buf); i++)
    {
        char c = device_id[i];
        if (c == ';' || c == '\r' || c == '\n')
        {
            continue;
        }
        g_station_id_buf[out++] = c;
    }
    g_station_id_buf[out] = '\0';

    return (out > 0) ? g_station_id_buf : NTRIP_CASTER_MOUNTPOINT;
}

static size_t ntrip_caster_format_sourcetable(char* out_buf, size_t out_size, bool is_v2)
{
    if (out_buf == NULL || out_size == 0)
    {
        return 0;
    }

    const char* station_id = ntrip_caster_station_id();
    const char* lat = config_get(CFG_BASE_LAT);
    const char* lon = config_get(CFG_BASE_LON);
    const char* height = config_get(CFG_BASE_HEIGHT);

    // Format standard 19-field NTRIP STR record with configured Reference Station ID,
    // Base LLH and RTCM3 message types enabled in BASE mode
    int body_len = snprintf(
        g_str_buf, sizeof(g_str_buf),
        "STR;" NTRIP_CASTER_MOUNTPOINT ";%s"
        ";RTCM 3.3;1005(1),1074(1),1084(1),1094(1),1124(1),1230(1);2;GPS+GLO+GAL+BDS;NONE;VNM;%s;%s;0;0;u-blox;none;B;N;9600;%s\r\n"
        "ENDSOURCETABLE\r\n",
        station_id, (lat != NULL) ? lat : "0.0", (lon != NULL) ? lon : "0.0", (height != NULL) ? height : "0.0"
    );

    if (body_len <= 0 || (size_t)body_len >= sizeof(g_str_buf))
    {
        return 0;
    }

    // NTRIP v2 uses HTTP/1.1 200 OK with gnss/sourcetable; NTRIP v1 uses SOURCETABLE 200 OK
    int total_len = 0;
    if (is_v2)
    {
        total_len = snprintf(
            out_buf, out_size,
            "HTTP/1.1 200 OK\r\n"
            "Ntrip-Version: Ntrip/2.0\r\n"
            "Server: NTRIP Caster\r\n"
            "Content-Type: gnss/sourcetable\r\n"
            "Content-Length: %d\r\n"
            "Connection: close\r\n"
            "\r\n"
            "%s",
            body_len, g_str_buf
        );
    }
    else
    {
        total_len = snprintf(
            out_buf, out_size,
            "SOURCETABLE 200 OK\r\n"
            "Server: NTRIP Caster\r\n"
            "Content-Type: text/plain\r\n"
            "Content-Length: %d\r\n"
            "Connection: close\r\n"
            "\r\n"
            "%s",
            body_len, g_str_buf
        );
    }

    if (total_len <= 0 || (size_t)total_len >= out_size)
    {
        return 0;
    }

    return (size_t)total_len;
}

// Log what a client sent to the caster (e.g. periodic GGA sentences), keeping
// only printable ASCII so binary data does not pollute the log
static void ntrip_caster_log_client_data(int fd, const char* data, size_t len)
{
    char log_buf[128];
    size_t out = 0;
    for (size_t i = 0; i < len && out < sizeof(log_buf) - 1; i++)
    {
        char c = data[i];
        if (c >= 0x20 && c < 0x7F)
        {
            log_buf[out++] = c;
        }
    }
    log_buf[out] = '\0';
    ESP_LOGI(TAG, "Client fd=%d sent %u bytes: %s", fd, (unsigned)len, log_buf);
}

// Log per-client streaming stats once per second: bytes sent, ring occupancy
// and queued frame count
static void ntrip_caster_log_client_stats(ntrip_caster_client_t* client, TickType_t now_ticks)
{
    if (pdTICKS_TO_MS(now_ticks - client->last_stats_ticks) < NTRIP_CASTER_STATS_INTERVAL_MS)
    {
        return;
    }

    ESP_LOGI(TAG, "Client fd=%d %s: sent %u bytes/s, ring %u/%u bytes, %u frame(s) queued",
             client->fd, inet_ntoa(client->addr.sin_addr),
             (unsigned)client->stats_sent_bytes,
             (unsigned)ntrip_caster_ring_used(client), (unsigned)NTRIP_CASTER_CLIENT_RING_SIZE,
             (unsigned)client->frame_count);
    client->last_stats_ticks = now_ticks;
    client->stats_sent_bytes = 0;
}

static void ntrip_caster_accept_clients(void)
{
    TickType_t now_ticks = xTaskGetTickCount();

    while (1)
    {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int fd = accept(g_listen_fd, (struct sockaddr*)&client_addr, &addr_len);
        if (fd < 0)
        {
            break;
        }

        // Replace the oldest pending handshake from the same IP so one rover
        // cannot fill the pending table with stale connections
        int evict = ntrip_caster_find_oldest_pending(&client_addr);
        if (evict >= 0)
        {
            ESP_LOGW(TAG, "Replacing pending connection from %s (fd=%d) with newer one",
                     inet_ntoa(client_addr.sin_addr), g_pending_clients[evict].fd);
            ntrip_caster_close_pending(&g_pending_clients[evict]);
        }

        int slot = -1;
        for (size_t i = 0; i < NTRIP_CASTER_MAX_PENDING; i++)
        {
            if (g_pending_clients[i].fd < 0)
            {
                slot = (int)i;
                break;
            }
        }

        if (slot < 0)
        {
            ESP_LOGW(TAG, "Pending handshake table full, rejecting client from %s", inet_ntoa(client_addr.sin_addr));
            close(fd);
            continue;
        }

        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0)
        {
            fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }

        int nodelay = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        ntrip_caster_reset_pending(&g_pending_clients[slot]);
        g_pending_clients[slot].fd = fd;
        g_pending_clients[slot].addr = client_addr;
        g_pending_clients[slot].start_ticks = now_ticks;
    }
}

static void ntrip_caster_process_pending(void)
{
    TickType_t now_ticks = xTaskGetTickCount();
    bool status_changed = false;

    for (size_t i = 0; i < NTRIP_CASTER_MAX_PENDING; i++)
    {
        ntrip_pending_client_t* p = &g_pending_clients[i];
        if (p->fd < 0)
        {
            continue;
        }

        if (pdTICKS_TO_MS(now_ticks - p->start_ticks) >= NTRIP_CASTER_RECV_TIMEOUT_MS)
        {
            ESP_LOGW(TAG, "Client handshake timed out, closing (fd=%d)", p->fd);
            ntrip_caster_close_pending(p);
            continue;
        }

        if (!p->sending_resp)
        {
            int r = recv(p->fd, p->req_buf + p->req_len, sizeof(p->req_buf) - 1 - p->req_len, MSG_DONTWAIT);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
            {
                ntrip_caster_close_pending(p);
                continue;
            }
            if (r < 0)
            {
                continue;
            }

            p->req_len += (size_t)r;
            p->req_buf[p->req_len] = '\0';

            bool hdr_complete = (strstr(p->req_buf, "\r\n\r\n") != NULL ||
                                 strstr(p->req_buf, "\n\n") != NULL ||
                                 p->req_len >= sizeof(p->req_buf) - 1);
            if (!hdr_complete)
            {
                continue;
            }

            // Detect NTRIP v2 via header; default to NTRIP v1 otherwise
            bool is_v2 = (strcasestr(p->req_buf, "Ntrip-Version: Ntrip/2.0") != NULL);
            const char* mount_prefix = "GET /" NTRIP_CASTER_MOUNTPOINT;
            size_t prefix_len = strlen(mount_prefix);

            // Check if the client is requesting the "/BASE" stream or the sourcetable (e.g., "GET /")
            bool is_base_mount = (strncmp(p->req_buf, mount_prefix, prefix_len) == 0) &&
                                 (p->req_buf[prefix_len] == ' ' || p->req_buf[prefix_len] == '\r' ||
                                  p->req_buf[prefix_len] == '\n' || p->req_buf[prefix_len] == '?');

            if (!is_base_mount)
            {
                ESP_LOGI(TAG, "Client %s requested sourcetable (v%d)", inet_ntoa(p->addr.sin_addr), is_v2 ? 2 : 1);
                p->resp_len = ntrip_caster_format_sourcetable(p->resp_buf, sizeof(p->resp_buf), is_v2);
                if (p->resp_len == 0)
                {
                    ntrip_caster_close_pending(p);
                    continue;
                }
                p->resp_sent = 0;
                p->is_stream = false;
                p->is_v2 = is_v2;
                p->sending_resp = true;
            }
            else
            {
                // Allow the handshake to proceed when the client table is full but
                // this client's IP already holds a slot: promotion replaces it
                if (ntrip_caster_find_free_client_slot() < 0 && ntrip_caster_find_oldest_client(&p->addr) < 0)
                {
                    ESP_LOGW(TAG, "Max clients reached, rejecting client from %s", inet_ntoa(p->addr.sin_addr));
                    ntrip_caster_close_pending(p);
                    continue;
                }

                // Send NTRIP v2 (HTTP/1.1 200 OK) or NTRIP v1 (ICY 200 OK) stream start response
                const char* ok_resp = is_v2 ? "HTTP/1.1 200 OK\r\n"
                                            "Ntrip-Version: Ntrip/2.0\r\n"
                                            "Server: NTRIP Caster\r\n"
                                            "Content-Type: gnss/data\r\n"
                                            "Cache-Control: no-store, no-cache, max-age=0\r\n"
                                            "Pragma: no-cache\r\n"
                                            "Connection: close\r\n"
                                            "\r\n"
                                          : "ICY 200 OK\r\n\r\n";

                p->resp_len = strlen(ok_resp);
                if (p->resp_len >= sizeof(p->resp_buf))
                {
                    ntrip_caster_close_pending(p);
                    continue;
                }
                memcpy(p->resp_buf, ok_resp, p->resp_len);
                p->resp_sent = 0;
                p->is_stream = true;
                p->is_v2 = is_v2;
                p->sending_resp = true;
            }
        }

        if (p->sending_resp)
        {
            ssize_t sent = send(p->fd, p->resp_buf + p->resp_sent, p->resp_len - p->resp_sent, MSG_DONTWAIT);
            if (sent > 0)
            {
                p->resp_sent += (size_t)sent;
            }
            else if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            {
                ntrip_caster_close_pending(p);
                continue;
            }

            if (p->resp_sent < p->resp_len)
            {
                continue;
            }

            if (!p->is_stream)
            {
                ntrip_caster_close_pending(p);
                continue;
            }

            int slot = ntrip_caster_find_free_client_slot();
            if (slot < 0)
            {
                // The client table filled up while this handshake was in flight:
                // replace the oldest client from the same IP, or the oldest
                // client overall as a last resort
                int evict = ntrip_caster_find_oldest_client(&p->addr);
                if (evict < 0)
                {
                    evict = ntrip_caster_find_oldest_client(NULL);
                }
                if (evict < 0)
                {
                    ESP_LOGW(TAG, "Max clients reached, rejecting client from %s", inet_ntoa(p->addr.sin_addr));
                    ntrip_caster_close_pending(p);
                    continue;
                }
                ESP_LOGW(TAG, "Replacing client connection from %s (fd=%d) with newer one",
                         inet_ntoa(p->addr.sin_addr), g_clients[evict].fd);
                ntrip_caster_close_client(&g_clients[evict]);
                slot = evict;
                status_changed = true;
            }

            int fd = p->fd;
            bool is_v2 = p->is_v2;
            struct sockaddr_in client_addr = p->addr;
            char req_line[96];
            size_t req_line_len = 0;
            while (req_line_len < sizeof(req_line) - 1 && p->req_buf[req_line_len] != '\0' &&
                   p->req_buf[req_line_len] != '\r' && p->req_buf[req_line_len] != '\n')
            {
                req_line[req_line_len] = p->req_buf[req_line_len];
                req_line_len++;
            }
            req_line[req_line_len] = '\0';
            ntrip_caster_reset_pending(p);

            int keepalive = 1;
            int keepidle = NTRIP_CASTER_KEEPALIVE_IDLE_S;
            int keepintvl = NTRIP_CASTER_KEEPALIVE_INTERVAL_S;
            int keepcnt = NTRIP_CASTER_KEEPALIVE_COUNT;
            setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &keepidle, sizeof(keepidle));
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl, sizeof(keepintvl));
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt, sizeof(keepcnt));

            ntrip_caster_reset_client(&g_clients[slot]);
            g_clients[slot].fd = fd;
            g_clients[slot].addr = client_addr;
            g_clients[slot].start_ticks = now_ticks;
            g_clients[slot].last_progress_ticks = now_ticks;
            g_clients[slot].last_stats_ticks = now_ticks;
            status_changed = true;
            ESP_LOGI(TAG, "Client connected to /" NTRIP_CASTER_MOUNTPOINT " (fd=%d, v%d, %s): %s",
                     fd, is_v2 ? 2 : 1, inet_ntoa(client_addr.sin_addr), req_line);
        }
    }

    if (status_changed)
    {
        ntrip_caster_update_status();
    }
}

static void ntrip_caster_check_clients(void)
{
    bool changed = false;
    for (size_t i = 0; i < NTRIP_CASTER_MAX_CLIENTS; i++)
    {
        int fd = g_clients[i].fd;
        if (fd < 0)
        {
            continue;
        }

        // Drain any incoming data from the rover (such as periodic NMEA GGA sentences),
        // log what the client sends, and detect if the client closed the TCP connection
        int r = recv(fd, g_drain_buf, sizeof(g_drain_buf), MSG_DONTWAIT);
        if (r > 0)
        {
            ntrip_caster_log_client_data(fd, g_drain_buf, (size_t)r);
        }
        else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
        {
            ESP_LOGI(TAG, "Client disconnected (fd=%d)", fd);
            ntrip_caster_close_client(&g_clients[i]);
            changed = true;
        }
    }

    if (changed)
    {
        ntrip_caster_update_status();
    }
}

static bool ntrip_caster_flush_client(ntrip_caster_client_t* client, TickType_t now_ticks, int32_t* total_sent)
{
    if (client->fd < 0 || client->frame_count == 0)
    {
        return false;
    }

    // Drop frames that exceeded the max delivery delay even if no newer frame
    // arrived, so a stalled client always recovers with the latest data
    while (client->frame_count > 0 &&
           pdTICKS_TO_MS(now_ticks - client->frames[0].tick) >= NTRIP_CASTER_MAX_DELAY_MS)
    {
        ntrip_caster_ring_pop(client);
    }
    if (client->frame_count == 0)
    {
        return false;
    }

    const ntrip_caster_frame_t* head = &client->frames[0];
    ssize_t sent = send(client->fd, client->ring + head->offset + client->head_sent,
                        head->len - client->head_sent, MSG_DONTWAIT);
    if (sent > 0)
    {
        client->head_sent += (size_t)sent;
        client->stats_sent_bytes += (uint32_t)sent;
        client->last_progress_ticks = now_ticks;
        *total_sent += (int32_t)sent;

        if (client->head_sent >= head->len)
        {
            ntrip_caster_ring_pop(client);
        }
        return false;
    }

    if (sent == 0 || (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)))
    {
        if (pdTICKS_TO_MS(now_ticks - client->last_progress_ticks) >= NTRIP_CASTER_NO_PROGRESS_TIMEOUT_MS)
        {
            ESP_LOGW(TAG, "Client made no send progress for %d ms, closing (fd=%d)",
                     NTRIP_CASTER_NO_PROGRESS_TIMEOUT_MS, client->fd);
            ntrip_caster_close_client(client);
            return true;
        }
        return false;
    }

    ESP_LOGW(TAG, "Send failed, closing client (fd=%d, errno=%d)", client->fd, errno);
    ntrip_caster_close_client(client);
    return true;
}

static void ntrip_caster_flush_all_clients(void)
{
    bool changed = false;
    int32_t total_sent = 0;
    TickType_t now_ticks = xTaskGetTickCount();

    for (size_t i = 0; i < NTRIP_CASTER_MAX_CLIENTS; i++)
    {
        ntrip_caster_client_t* c = &g_clients[i];
        if (c->fd < 0)
        {
            continue;
        }

        if (ntrip_caster_flush_client(c, now_ticks, &total_sent))
        {
            changed = true;
            continue;
        }

        ntrip_caster_log_client_stats(c, now_ticks);
    }

    ntrip_caster_add_sent_bytes(total_sent);
    if (changed)
    {
        ntrip_caster_update_status();
    }
}

static void ntrip_caster_broadcast_frame(const uint8_t* frame, size_t frame_len, TickType_t tick)
{
    if (frame == NULL || frame_len == 0 || frame_len > NTRIP_CASTER_CLIENT_RING_SIZE)
    {
        return;
    }

    // Queue the whole frame on every active client. A congested client drops
    // its oldest queued frames instead of missing the newest ones
    for (size_t i = 0; i < NTRIP_CASTER_MAX_CLIENTS; i++)
    {
        ntrip_caster_client_t* c = &g_clients[i];
        if (c->fd >= 0)
        {
            ntrip_caster_ring_append(c, frame, frame_len, tick);
        }
    }
}

static void ntrip_caster_consume_rtcm_frames(void)
{
    size_t pos = 0;

    while (pos < g_rtcm_len)
    {
        // Sync to next 0xD3 RTCM3 preamble
        const uint8_t* sync = memchr(g_rtcm_buf + pos, RTCM3_PREAMBLE, g_rtcm_len - pos);
        if (sync == NULL)
        {
            g_rtcm_len = 0;
            return;
        }

        pos = (size_t)(sync - g_rtcm_buf);
        size_t avail = g_rtcm_len - pos;
        if (avail < RTCM3_HEADER_LEN)
        {
            break;
        }

        // Upper 6 bits of byte 1 are reserved and must be 0 in RTCM3
        if ((g_rtcm_buf[pos + 1] & 0xFCU) != 0)
        {
            pos++;
            continue;
        }

        size_t payload_len = ((size_t)(g_rtcm_buf[pos + 1] & 0x03U) << 8) | g_rtcm_buf[pos + 2];
        size_t frame_len = RTCM3_HEADER_LEN + payload_len + RTCM3_CRC_LEN;
        if (frame_len > RTCM3_MAX_FRAME)
        {
            pos++;
            continue;
        }

        if (avail < frame_len)
        {
            break;
        }

        uint32_t expected_crc = ((uint32_t)g_rtcm_buf[pos + frame_len - 3] << 16) |
                                ((uint32_t)g_rtcm_buf[pos + frame_len - 2] << 8) |
                                (uint32_t)g_rtcm_buf[pos + frame_len - 1];
        uint32_t actual_crc = rtcm3_crc24q(g_rtcm_buf + pos, frame_len - RTCM3_CRC_LEN);
        if (actual_crc != expected_crc)
        {
            pos++;
            continue;
        }

        ntrip_caster_broadcast_frame(g_rtcm_buf + pos, frame_len, xTaskGetTickCount());
        pos += frame_len;
    }

    if (pos > 0)
    {
        size_t remain = g_rtcm_len - pos;
        if (remain > 0)
        {
            memmove(g_rtcm_buf, g_rtcm_buf + pos, remain);
        }
        g_rtcm_len = remain;
    }

    if (g_rtcm_len >= sizeof(g_rtcm_buf))
    {
        g_rtcm_len = 0;
    }
}

static void ntrip_caster_process_rtcm(const uint8_t* data, size_t len)
{
    if (data == NULL || len == 0)
    {
        return;
    }

    size_t offset = 0;
    while (offset < len)
    {
        size_t space = sizeof(g_rtcm_buf) - g_rtcm_len;
        size_t copy_len = (len - offset < space) ? (len - offset) : space;
        memcpy(g_rtcm_buf + g_rtcm_len, data + offset, copy_len);
        g_rtcm_len += copy_len;
        offset += copy_len;

        ntrip_caster_consume_rtcm_frames();
    }
}

static void ntrip_caster_task(void* arg)
{
    (void)arg;
    ESP_LOGI(TAG, "NTRIP caster task started on port %d", NTRIP_CASTER_PORT);

    while (1)
    {
        // Idle state (ROVER or PPP mode): close all connected clients and do NOT read UART2
        if (!g_caster_active)
        {
            if (g_caster_running)
            {
                ntrip_caster_close_all_clients();
                g_rtcm_len = 0;
                g_caster_running = false;
                ESP_LOGI(TAG, "NTRIP caster entered idle state");
            }

            // Drain any connection attempts while idle so the listen backlog does not fill up
            struct sockaddr_in client_addr;
            socklen_t addr_len = sizeof(client_addr);
            int fd;
            while ((fd = accept(g_listen_fd, (struct sockaddr*)&client_addr, &addr_len)) >= 0)
            {
                close(fd);
                addr_len = sizeof(client_addr);
            }

            vTaskDelay(pdMS_TO_TICKS(NTRIP_CASTER_IDLE_DELAY_MS));
            continue;
        }

        // Transitioning from Idle to Active (BASE mode): flush stale UART2 RX bytes and reset counters
        if (!g_caster_running)
        {
            uart_flush_input(UART2_PORT);
            g_rtcm_len = 0;
            status_set_int(STT_NTRIP_CONN_COUNT, 0);
            status_set_int(STT_NTRIP_SENT_BYTES, 0);
            status_set_int(STT_NTRIP_SERVER_STATUS, CONN_DISCONNECTED);
            g_caster_running = true;
            ESP_LOGI(TAG, "NTRIP caster active in BASE mode");
        }

        // Accept new connections, advance non-blocking handshakes, clean up disconnected clients,
        // and flush queued RTCM3 frames to all active clients
        ntrip_caster_accept_clients();
        ntrip_caster_process_pending();
        ntrip_caster_check_clients();
        ntrip_caster_flush_all_clients();

        // Read RTCM3 bytes from UART2 and broadcast complete, CRC-verified frames
        int len = uart_read_bytes(UART2_PORT, g_uart_buf, sizeof(g_uart_buf), pdMS_TO_TICKS(NTRIP_CASTER_UART_TIMEOUT_MS));
        if (len > 0 && g_caster_active)
        {
            ntrip_caster_process_rtcm(g_uart_buf, (size_t)len);
        }
    }
}

esp_err_t ntrip_caster_init(void)
{
    if (g_caster_task_handle != NULL)
    {
        return ESP_OK;
    }

    for (size_t i = 0; i < NTRIP_CASTER_MAX_CLIENTS; i++)
    {
        ntrip_caster_reset_client(&g_clients[i]);
    }
    for (size_t i = 0; i < NTRIP_CASTER_MAX_PENDING; i++)
    {
        ntrip_caster_reset_pending(&g_pending_clients[i]);
    }

    // Create a non-blocking TCP listening socket on port 2101 for all network interfaces (SoftAP + STA)
    g_listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (g_listen_fd < 0)
    {
        ESP_LOGE(TAG, "Failed to create listen socket: errno %d", errno);
        return ESP_FAIL;
    }

    int opt = 1;
    setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    int flags = fcntl(g_listen_fd, F_GETFL, 0);
    if (flags >= 0)
    {
        fcntl(g_listen_fd, F_SETFL, flags | O_NONBLOCK);
    }

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(NTRIP_CASTER_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    if (bind(g_listen_fd, (struct sockaddr*)&addr, sizeof(addr)) != 0)
    {
        ESP_LOGE(TAG, "Failed to bind socket on port %d: errno %d", NTRIP_CASTER_PORT, errno);
        close(g_listen_fd);
        g_listen_fd = -1;
        return ESP_FAIL;
    }

    if (listen(g_listen_fd, NTRIP_CASTER_LISTEN_BACKLOG) != 0)
    {
        ESP_LOGE(TAG, "Failed to listen on port %d: errno %d", NTRIP_CASTER_PORT, errno);
        close(g_listen_fd);
        g_listen_fd = -1;
        return ESP_FAIL;
    }

    if (xTaskCreate(ntrip_caster_task, "ntrip_caster", 4096, NULL, 5, &g_caster_task_handle) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create NTRIP caster task");
        close(g_listen_fd);
        g_listen_fd = -1;
        g_caster_task_handle = NULL;
        return ESP_FAIL;
    }

    return ESP_OK;
}

void ntrip_caster_start(void)
{
    g_caster_active = true;
}

void ntrip_caster_stop(void)
{
    // Signal task to enter idle state and wait until all clients are closed and UART2 reading stops
    g_caster_active = false;
    while (g_caster_running)
    {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
