/*
 * This file is part of the sslsosk project.
 * Copyright 2023 Edward V. Emelianov <edward.emelianoff@gmail.com>.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <inttypes.h>
#include <usefull_macros.h>

#include "cmdlnopts.h"
#include "daemon.h" // isrunning
#include "handlers_list.h"
#include "io.h"
#include "motors.h"
#include "server.h"

#define MAX_CLIENT_OUTBUF (64 * 1024)

typedef struct{
    SSL *ssl;               // client's SSL
    char *outbuf;           // output buffer
    size_t outlen;          // length of data in `outbuf`
    size_t outcap;          // full capacity of `outbuf`
    double conn_start;      // time of connection start
    double write_wait_start;// starting time of last writing process
    int handshaking;        // 1 = SSL_accept in progress, 0 = connection established
    int dead;               // dead by timeout
}client_slot_t;

typedef int (*send_reply_fn)(void *ctx, const char *str);

static int ssl_reply_cb(void *ctx, const char *str){
    if(!str || !ctx) return FALSE;
    client_slot_t *slot = (client_slot_t *) ctx;
    if(slot->dead) return FALSE;
    size_t len = strlen(str);
    if(len == 0) return TRUE;

    if(slot->outlen + len > MAX_CLIENT_OUTBUF){
        LOGERR("Client output buffer limit exceeded (%zu bytes), dropping client", slot->outlen + len);
        slot->dead = 1;
        return FALSE;
    }
    if(slot->outlen + len > slot->outcap){
        size_t newcap = slot->outcap ? slot->outcap * 2 : IOBUF_LEN;
        while(newcap < slot->outlen + len) newcap *= 2;
        char *nb = realloc(slot->outbuf, newcap);
        if(!nb){
            LOGERR("realloc() failed for client output buffer");
            slot->dead = 1;
            return FALSE;
        }
        slot->outbuf = nb;
        slot->outcap = newcap;
    }
    memcpy(slot->outbuf + slot->outlen, str, len);
    slot->outlen += len;
    if(slot->write_wait_start == 0.){
        slot->write_wait_start = sl_dtime();
    }
    return TRUE;
}

// return FALSE for [almost] dead client
static int flush_client_outbuf(client_slot_t *slot){
    if(!slot || !slot->ssl || slot->dead) return FALSE;
    if(slot->outlen == 0){
        slot->write_wait_start = 0.;
        return TRUE;
    }
    if(slot->write_wait_start > 0. && (sl_dtime() - slot->write_wait_start > G.acc_timeout)){
        LOGERR("Client write timeout (> %.1f s), dropping slow client", G.acc_timeout);
        return FALSE;
    }
    ERR_clear_error();
    int w = SSL_write(slot->ssl, slot->outbuf, (int)slot->outlen);
    if(w > 0){
        if((size_t)w < slot->outlen){
            memmove(slot->outbuf, slot->outbuf + w, slot->outlen - (size_t)w);
            slot->outlen -= (size_t)w;
            slot->write_wait_start = sl_dtime();
        }else{
            slot->outlen = 0;
            slot->write_wait_start = 0.;
        }
        return TRUE;
    }
    int err = SSL_get_error(slot->ssl, w);
    if(err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE){
        return TRUE; // try next time
    }
    LOGERR("SSL_write() failed (err=%d)", err);
    return 0;
}

static int tty_reply_cb(void *ctx, const char *str){
    sl_tty_t *tty = (sl_tty_t*)ctx;
    size_t len = strlen(str);
    return (sl_tty_write(tty->comfd, str, len) == 0);
}

// handlers: `index` - command index in list, `value` - setter's value or getter's answer
typedef sl_sock_hresult_e (*handler_t)(int index, char value[SL_VAL_LEN]);

// struct for setters/getters
typedef struct{
    const char *command;
    handler_t handler;
    const char *helpstring;
} command_t;

static const char maxcl[] = "Max client number reached, connect later\n";
static const char sslerr[] = "SSL error occured\n";

// declaration of handlers
#define NEW_HANDLER(name, unused)  \
static sl_sock_hresult_e name ## _handler(int, char[SL_VAL_LEN]); // static const char* cmd_ ## name = STR(name);
HANDLERS_LIST()
#undef NEW_HANDLER

// commands list
#define NEW_HANDLER(name, help)  \
    { STR(name), name ## _handler, help },
command_t command_list[] = {
    HANDLERS_LIST()
};
#undef NEW_HANDLER
// index of command like `current_idx`
#define NEW_HANDLER(name, help)  \
    name ## _idx,
enum{
    HANDLERS_LIST()
};
#undef NEW_HANDLER

#define HANDLERS_AMOUNT (sizeof(command_list) / sizeof(command_t))
#define ISSETTER(x) (0 != x[0])

// search handler by name
static int search_handler(const char *);

// Unified command processor for both SSL and RS-485
static int process_command_line(const char *line, send_reply_fn send_fn, void *io_ctx){
    char buf[IOBUF_LEN], key[SL_KEY_LEN], val[SL_VAL_LEN];
    if(!line || !*line || !send_fn || !io_ctx) return FALSE;
    snprintf(buf, sizeof(buf)-1, "%s", line);
    size_t clen = strlen(buf);
    // Strip trailing \r or \n
    while(clen > 0 && (buf[clen-1] == '\r' || buf[clen-1] == '\n')){
        buf[--clen] = 0;
    }
    int got = sl_get_keyval(buf, key, val);
    if(got == 0) return TRUE; // empty string or comment

    int h_idx = search_handler(key);
    sl_sock_hresult_e result = RESULT_BADKEY;
    if(-1 != h_idx){
        if(got == 1) val[0] = 0; // getter
        result = command_list[h_idx].handler(h_idx, val);
    }else{
        if(0 == strcmp(key, "help")){
            for(size_t i = 0; i < HANDLERS_AMOUNT; ++i){
                snprintf(buf, IOBUF_LEN-1, "%s: %s\n", command_list[i].command, command_list[i].helpstring);
                if(!send_fn(io_ctx, buf)) return FALSE;
            }
            return TRUE;
        }
    }
    if(result != RESULT_SILENCE) snprintf(buf, IOBUF_LEN-1, "%s", sl_sock_hresult2str(result));
    else snprintf(buf, IOBUF_LEN-1, "%s=%s\n", key, val);
    return send_fn(io_ctx, buf);
}

static void handle_backup_tty(sl_tty_t *tty, sl_ringbuffer_t *rb, double *last_act_time){
    int n = sl_tty_read(tty);
    if(n > 0){
        *last_act_time = sl_dtime();
        if(sl_RB_freesize(rb) < (size_t)n) sl_RB_clearbuf(rb); // prevent stall on garbage
        sl_RB_write(rb, (uint8_t*)tty->buf, n);
    }
    char line[IOBUF_LEN];
    while(sl_RB_readline(rb, line, sizeof(line)) > 0){
        LOGDBG("Backup TTY message: '%s'", line);
        process_command_line(line, tty_reply_cb, tty);
    }
}

static void drop_client_slot(struct pollfd *poll_set, client_slot_t *slots, int *nfd, int *fdidx){
    int idx = *fdidx;
    int cfd = poll_set[idx].fd;
    if(slots[idx].ssl){
        SSL_shutdown(slots[idx].ssl);
        SSL_free(slots[idx].ssl);
        slots[idx].ssl = NULL;
    }
    FREE(slots[idx].outbuf);
    memset(&slots[idx], 0, sizeof(client_slot_t));
    ERR_clear_error();
    LOGMSG("Client fd=%d disconnected", cfd);
    DBG("Client fd=%d disconnected", cfd);
    close(cfd);
    if(--(*nfd) > idx){
        poll_set[idx] = poll_set[*nfd];
        slots[idx] = slots[*nfd];
        memset(&slots[*nfd], 0, sizeof(client_slot_t));
        --(*fdidx);
    }
}

// read client data; return FALSE for dead client
static int handle_client_read(client_slot_t *slot){
    char buf[IOBUF_LEN + 1];
    int l = read_string(slot->ssl, buf, IOBUF_LEN);
    if(l < 0){
        //LOGERR("Client disconnected or SSL error");
        return FALSE;
    }
    if(l == 0) return TRUE;
    buf[l] = 0;
    char *eol = strchr(buf, '\n');
    if(eol) *eol = 0;
    eol = strchr(buf, '\r'); // drop '\r'
    if(eol) *eol = 0;
    if(buf[0] == 0) return TRUE;
    DBG("SSL fd=%d, message: '%s'", SSL_get_fd(slot->ssl), buf);
    return process_command_line(buf, ssl_reply_cb, slot);
}

// main server process
void serverproc(SSL_CTX *ctx, int fd){
    int enable = 1;
    if(ioctl(fd, FIONBIO, (void *)&enable) < 0){
        LOGERR("Can't make socket nonblocking");
        ERRX("ioctl()");
    }
    sl_tty_t *btty = open_backup_tty();
    sl_ringbuffer_t *tty_rb = btty ? sl_RB_new(IOBUF_LEN * 4) : NULL;
    double last_act_time = 0.; // time of last activity

    // poll_set[0] = listen sock, poll_set[1] = backup tty (if any), poll_set[2..] = SSL clients
    int base_idx = btty ? 2 : 1;
    int nfd = base_idx;
    struct pollfd poll_set[BACKLOG + 2];
    client_slot_t slots[BACKLOG + 2];
    memset(poll_set, 0, sizeof(poll_set));
    memset(slots, 0, sizeof(slots));

    poll_set[0].fd = fd;
    poll_set[0].events = POLLIN;
    if(btty){
        poll_set[1].fd = btty->comfd;
        poll_set[1].events = POLLIN;
    }

    while(isrunning){
        motors_process();
        io_process();
        poll(poll_set, nfd, 1);

        // 1. Check backup RS-485 channel
        if(btty && (poll_set[1].revents & POLLIN)){
            handle_backup_tty(btty, tty_rb, &last_act_time);
        }

        // 2. Accept new TCP connections immediately without blocking on SSL_accept
        if(poll_set[0].revents & POLLIN){
            struct sockaddr_in addr;
            socklen_t len = sizeof(addr);
            int client = accept4(fd, (struct sockaddr*)&addr, &len, SOCK_NONBLOCK);
            if(client >= 0){
                LOGMSG("Client %s connected to port %d (fd=%d)", inet_ntoa(addr.sin_addr), ntohs(addr.sin_port), client);
                if(nfd >= BACKLOG + base_idx){
                    LOGWARN("Max amount of connections: disconnect fd=%d", client);
                    send(client, maxcl, sizeof(maxcl)-1, MSG_NOSIGNAL);
                    shutdown(client, SHUT_WR);
                    usleep(50000);
                    close(client);
                }else{
                    SSL *ssl = SSL_new(ctx);
                    if(!ssl){
                        close(client);
                    }else{
                        SSL_set_fd(ssl, client);
                        slots[nfd].ssl = ssl;
                        slots[nfd].conn_start = sl_dtime();
                        slots[nfd].handshaking = 1;
                        memset(&poll_set[nfd], 0, sizeof(struct pollfd));
                        poll_set[nfd].fd = client;
                        poll_set[nfd].events = POLLIN | POLLOUT;
                        ++nfd;
                    }
                }
            }
        }

        // 3. Scan SSL connections (both handshaking and active)
        int active_ssl_clients = 0;
        for(int fdidx = base_idx; fdidx < nfd; ++fdidx){
            short rev = poll_set[fdidx].revents;
            //if((rev & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) == 0) continue;
            int cfd = poll_set[fdidx].fd;
            if(rev & (POLLHUP | POLLERR | POLLNVAL)){
                drop_client_slot(poll_set, slots, &nfd, &fdidx);
                continue;
            }
            if(slots[fdidx].handshaking){
                if(sl_dtime() - slots[fdidx].conn_start > G.acc_timeout){
                    LOGERR("SSL_accept() timeout on fd=%d", cfd);
                    send(cfd, sslerr, sizeof(sslerr)-1, MSG_NOSIGNAL | MSG_DONTWAIT);
                    drop_client_slot(poll_set, slots, &nfd, &fdidx);
                    continue;
                }
                if(rev & (POLLIN | POLLOUT)){
                    ERR_clear_error();
                    int x = SSL_accept(slots[fdidx].ssl);
                    if(x == 1){
                        slots[fdidx].handshaking = 0;
                        poll_set[fdidx].events = POLLIN;
                        ++active_ssl_clients;
                        DBG("SSL handshake completed on fd=%d", cfd);
                    }else{
                        int err = SSL_get_error(slots[fdidx].ssl, x);
                        if(err == SSL_ERROR_WANT_READ){
                            poll_set[fdidx].events = POLLIN;
                        }else if(err == SSL_ERROR_WANT_WRITE){
                            poll_set[fdidx].events = POLLOUT;
                        }else{
                            LOGERR("SSL_accept() failed on fd=%d (err=%d)", cfd, err);
                            send(cfd, sslerr, sizeof(sslerr)-1, MSG_NOSIGNAL | MSG_DONTWAIT);
                            drop_client_slot(poll_set, slots, &nfd, &fdidx);
                        }
                    }
                }
                continue;
            }

            ++active_ssl_clients;
            if(rev & POLLIN){
                if(!handle_client_read(&slots[fdidx])){
                    drop_client_slot(poll_set, slots, &nfd, &fdidx);
                    continue;
                }
            }
            if(slots[fdidx].outlen > 0){
                if(!flush_client_outbuf(&slots[fdidx])){
                    drop_client_slot(poll_set, slots, &nfd, &fdidx);
                    continue;
                }
            }
            if(slots[fdidx].dead){
                drop_client_slot(poll_set, slots, &nfd, &fdidx);
                continue;
            }
            poll_set[fdidx].events = POLLIN | (slots[fdidx].outlen > 0 ? POLLOUT : 0);
        }
        // update activity time if there's at least one SSL client connected
        if(active_ssl_clients > 0) last_act_time = sl_dtime();
        // Stop motors if all channels where silent for > 5s OR immediatelly after last SSL client
        //    disconnected if there's no backup channel
        if((!btty && active_ssl_clients == 0) || (sl_dtime() - last_act_time > 5.0)){
            if(fabs(motors_get_speedsetpoint()) > SPEED_TOLERANCE){
                DBG("STOP; active=%d, Dt=%g", active_ssl_clients, sl_dtime() - last_act_time);
                LOGERR("Stop motors: no clients connected!");
                motors_stop();
            }
        }
    }

    for(int i = base_idx; i < nfd; ++i){
        if(slots[i].ssl){
            SSL_shutdown(slots[i].ssl);
            SSL_free(slots[i].ssl);
            FREE(slots[i].outbuf);
        }
        if(poll_set[i].fd >= 0) close(poll_set[i].fd);
    }
    if(tty_rb) sl_RB_delete(&tty_rb);
    if(btty) sl_tty_close(&btty);
    motors_stop();
    motors_process();
    motors_close();
}

/****************** Protocol handlers (return 0 in case of success or error code >0 if failed) ******************/
static sl_sock_hresult_e adc_handler(int _U_ index, char value[SL_VAL_LEN]){
    int I; uint16_t val;
    // have setter format: adc=x for reading x channel
    if(!ISSETTER(value) || !sl_str2i(&I, value)) return RESULT_BADVAL;
    if(!io_read_adc(I, &val)) return RESULT_BADVAL;
    snprintf(value,  SL_VAL_LEN-1, "%d", val);
    return RESULT_SILENCE;
}

static sl_sock_hresult_e forbidden_handler(int _U_ index, char value[SL_VAL_LEN]){
    int I;
    if(ISSETTER(value)){
        if(!sl_str2i(&I, value)) return RESULT_BADVAL;
        if(I) io_relay_on(RELAY_BLOCK_MOTORS);
        else io_relay_off(RELAY_BLOCK_MOTORS);
        return RESULT_OK;
    }
    uint32_t relays;
    io_read_relays(&relays);
    snprintf(value,  SL_VAL_LEN-1, "%s", (relays & 1 << RELAY_BLOCK_MOTORS) ? "1" : "0");
    return RESULT_SILENCE;
}

static sl_sock_hresult_e inputs_handler(int _U_ index, char value[SL_VAL_LEN]){
    if(ISSETTER(value)) return RESULT_BADVAL;
    uint32_t Istate;
    io_read_inputs(&Istate);
    snprintf(value, SL_VAL_LEN, "%" PRIu32, Istate);
    return RESULT_SILENCE;
}

// common getter for all relay commands
static void read_relays(char value[SL_VAL_LEN]){
    uint32_t Rstate;
    io_read_relays(&Rstate);
    snprintf(value, SL_VAL_LEN, "%" PRIu32, Rstate);
}

static sl_sock_hresult_e relayon_handler(int _U_ index, char value[SL_VAL_LEN]){
    if(!ISSETTER(value)){
        read_relays(value);
        return RESULT_SILENCE;
    }
    int I;
    if(!sl_str2i(&I, value)) return RESULT_BADVAL;
    if(!io_relay_on(I)) return RESULT_FAIL;
    return RESULT_OK;
}

static sl_sock_hresult_e relayoff_handler(int _U_ index, char value[SL_VAL_LEN]){
    if(!ISSETTER(value)){
        read_relays(value);
        return RESULT_SILENCE;
    }
    int I;
    if(!sl_str2i(&I, value)) return RESULT_BADVAL;
    if(!io_relay_off(I)) return RESULT_FAIL;
    return RESULT_OK;
}

static sl_sock_hresult_e relayset_handler(int _U_ index, char value[SL_VAL_LEN]){
    if(!ISSETTER(value)){
        read_relays(value);
        return RESULT_SILENCE;
    }
    int I;
    if(!sl_str2i(&I, value)) return RESULT_BADVAL;
    io_set_relays((uint32_t)I);
    return RESULT_OK;
}

// key - keyword (command name), value - i/o buffer (value[0]==0 for getters)
/*
sl_sock_hresult_e current_handler(int _U_ index, char _U_ value[SL_VAL_LEN]){
    double D;
    if(ISSETTER(value)){
        if(!sl_str2d(&D, value) || !motors_set_curntsetpoint(D)) return RESULT_BADVAL;
        return RESULT_OK;
    }
    snprintf(value,  SL_VAL_LEN-1, "%.3f", motors_get_curntsetpoint());
    return RESULT_SILENCE;
}*/

static sl_sock_hresult_e motcurrent_handler(int _U_ index, char value[SL_VAL_LEN]){
    if(ISSETTER(value)) return RESULT_BADVAL; // only getter
    double D;
    if(!motors_get_actcurrent(&D)) return RESULT_FAIL;
    snprintf(value,  SL_VAL_LEN-1, "%.3f", D);
    return RESULT_SILENCE;
}

static sl_sock_hresult_e motnum_handler(int _U_ index, char _U_ value[SL_VAL_LEN]){
    int I;
    if(ISSETTER(value)){
        if(!sl_str2i(&I, value) || !motors_set_activenum(I)) return RESULT_BADVAL;
        return RESULT_OK;
    }
    snprintf(value, SL_VAL_LEN-1, "%d", motors_get_activenum());
    return RESULT_SILENCE;
}

static sl_sock_hresult_e motspeed_handler(int _U_ index, char _U_ value[SL_VAL_LEN]){
    if(ISSETTER(value)) return RESULT_BADVAL; // only getter
    double D;
    if(!motors_get_actspeed(&D)) return RESULT_FAIL;
    snprintf(value,  SL_VAL_LEN-1, "%.3f", D);
    return RESULT_SILENCE;
}

static sl_sock_hresult_e motstatus_handler(int _U_ index, char _U_ value[SL_VAL_LEN]){
    if(ISSETTER(value)) return RESULT_BADVAL; // only getter
    int I;
    if(!motors_get_actstatus(&I)) return RESULT_FAIL;
    snprintf(value, SL_VAL_LEN-1, "%d", I);
    return RESULT_SILENCE;
}
/*
sl_sock_hresult_e relay_handler(int _U_ index, char _U_ value[SL_VAL_LEN]){
    return RESULT_SILENCE;
}*/

static sl_sock_hresult_e speed_handler(int _U_ index, char _U_ value[SL_VAL_LEN]){
    double D;
    if(ISSETTER(value)){
        if(!sl_str2d(&D, value)) return RESULT_BADVAL;
        return motors_set_speedsetpoint(D);
    }
    snprintf(value,  SL_VAL_LEN-1, "%.3f", motors_get_speedsetpoint());
    return RESULT_SILENCE;
}

static sl_sock_hresult_e stop_handler(int _U_ index, char _U_ value[SL_VAL_LEN]){
    if(ISSETTER(value)) return RESULT_BADVAL; // not setter
    motors_stop();
    return RESULT_OK;
}

static sl_sock_hresult_e nmotors_handler(int _U_ index, char value[SL_VAL_LEN]){
    if(ISSETTER(value)) return RESULT_BADVAL; // only getter
    snprintf(value,  SL_VAL_LEN-1, "%d", motors_get_working_amount());
    return RESULT_SILENCE;
}

static sl_sock_hresult_e logprefix_handler(int _U_ index, char _U_ value[SL_VAL_LEN]){
    if(ISSETTER(value)){
        // chkeck `value`:
        if(set_logfile_prefix(value)) return RESULT_OK;
        return RESULT_BADVAL;
    } else get_logfile_prefix(value);
    return RESULT_SILENCE;
}

static sl_sock_hresult_e startlog_handler(int _U_ index, char _U_ value[SL_VAL_LEN]){
    if(ISSETTER(value)) return RESULT_BADVAL; // not setter
    if(start_log()) return RESULT_OK;
    return RESULT_FAIL;
}

static sl_sock_hresult_e stoplog_handler(int _U_ index, char _U_ value[SL_VAL_LEN]){
    if(ISSETTER(value)) return RESULT_BADVAL; // not setter
    stop_log();
    return RESULT_OK;
}

// binary search handler by name
static int search_handler(const char *name){
    int low = 0;
    int high = HANDLERS_AMOUNT - 1;
#ifdef EBUG
    int iter = 0;
#endif

    while(low <= high){
#ifdef EBUG
        ++iter;
#endif
        int mid = low + (high - low) / 2;
        // Compare the target string with the struct's string field
        int res = strcmp(name, command_list[mid].command);
        if(res == 0){
            //DBG("Found %s by %d iterations\n", name, iter);
            return mid; // Target found, return index
        }else if(res < 0){
            high = mid - 1; // Target is smaller, search left half
        }else{
            low = mid + 1;  // Target is larger, search right half
        }
    }
    DBG("%s not found by %d iterations\n", name, iter);
    return -1;
}
