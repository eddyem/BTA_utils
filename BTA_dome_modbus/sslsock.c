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

#include <netinet/tcp.h>
#include <pthread.h>
#include <resolv.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <usefull_macros.h>

#include "cmdlnopts.h"
#include "sslsock.h"
#ifdef SERVER
#include "io.h"
#include "motors.h"
#include "server.h"
#else
#include "client.h"
#endif

sl_tty_t *open_backup_tty(){
    if(!G.backupdev) return NULL;
    sl_tty_t *tty = sl_tty_new(G.backupdev, G.backupspeed, IOBUF_LEN * 2);
    if(!tty){
        LOGERR("Can't allocate TTY struct for %s", G.backupdev);
        WARNX("Can't allocate TTY struct for %s", G.backupdev);
        return NULL;
    }
    if(G.backupfmt && !sl_tty_setformat(tty, G.backupfmt)){
        LOGERR("Invalid serial format '%s'", G.backupfmt);
        WARNX("Invalid serial format '%s'", G.backupfmt);
        sl_tty_close(&tty);
        return NULL;
    }
    if(!sl_tty_open(tty, 1)){
        LOGERR("Can't open backup TTY %s @ %d (%s)", G.backupdev, G.backupspeed, G.backupfmt);
        WARNX("Can't open backup TTY %s", G.backupdev);
        sl_tty_close(&tty);
        return NULL;
    }
    sl_tty_tmout(1000); // 1ms select timeout inside sl_tty_read
    LOGMSG("Opened backup TTY %s @ %d (%s)", G.backupdev, G.backupspeed, G.backupfmt);
    return tty;
}

#ifdef SERVER
static int OpenConn(int port){
    int sd = socket(PF_INET, SOCK_STREAM, 0);
    if(sd < 0){
        LOGERR("Can't open socket");
        ERRX("socket()");
    }
    int enable = 1;
    if(setsockopt(sd, SOL_SOCKET, SO_REUSEADDR, (void *)&enable, sizeof(int)) < 0){
        LOGERR("Can't apply SO_REUSEADDR to socket");
        ERR("setsockopt()");
    }
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;
    if(bind(sd, (struct sockaddr*)&addr, sizeof(addr))){
        LOGWARN("Can't bind port %d", port);
        ERR("bind()");
    }
    if(listen(sd, BACKLOG)){
        LOGWARN("Can't listen()");
        ERR("listen()");
    }
    return sd;
}
#else
void ssl_reconn_reset(ssl_reconn_t *rc){
    if(!rc) return;
    if(rc->ssl){
        SSL_free(rc->ssl);
        rc->ssl = NULL;
    }
    if(rc->fd >= 0){
        close(rc->fd);
        rc->fd = -1;
    }
    DBG("---> RECONN_IDLE");
    rc->state = RECONN_IDLE;
    ERR_clear_error();
}

// Non-blocking connection state machine.
// Returns ready SSL* when connected, or NULL while idle/in-progress.
SSL *ssl_reconn_step(SSL_CTX *ctx, ssl_reconn_t *rc){
    if(!ctx || !rc || !G.serverhost) return NULL;
    double now = sl_dtime();

    switch(rc->state){
    case RECONN_IDLE:
        if(rc->last_attempt > 0. && (now - rc->last_attempt < G.reconn_timeout)){
            return NULL;
        }
        DBG("RECONN_IDLE");
        rc->last_attempt = now;

        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(atoi(G.port));
        if(inet_pton(AF_INET, G.serverhost, &addr.sin_addr) != 1){
            LOGERR("Invalid IPv4 address '%s'", G.serverhost);
            DBG("Invalid IP addr");
            return NULL;
        }

        int sd = socket(PF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        if(sd < 0){
            WARN("socket()");
            LOGWARN("socket() error");
            return NULL;
        }
        // set timeout in ms
        unsigned int user_tmout = (unsigned int)(G.acc_timeout * 1000.);
        if(user_tmout < 500) user_tmout = 500;
        setsockopt(sd, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_tmout, sizeof(user_tmout));

        int res = connect(sd, (struct sockaddr*)&addr, sizeof(addr));
        if(res == 0){
            rc->fd = sd;
            rc->ssl = SSL_new(ctx);
            if(!rc->ssl){
                DBG("SSL_new() error");
                ssl_reconn_reset(rc);
                return NULL;
            }
            SSL_set_fd(rc->ssl, rc->fd);
            rc->start_time = now;
            rc->state = RECONN_SSL_HANDSHAKE;
            DBG("---> RECONN_SSL_HANDSHAKE");
        }else if(errno == EINPROGRESS){
            rc->fd = sd;
            rc->start_time = now;
            rc->state = RECONN_TCP_CONNECTING;
            DBG("---> RECONN_TCP_CONNECTING");
        }else{
            WARN("connect()");
            close(sd);
        }
        return NULL;

    case RECONN_TCP_CONNECTING:
        if(now - rc->start_time > G.acc_timeout){
            DBG("reset conn (timeout)");
            ssl_reconn_reset(rc);
            return NULL;
        }
        DBG("RECONN_TCP_CONNECTING");
        struct pollfd pfd = { .fd = rc->fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, 0);
        if(pr == 0){
            DBG("Still connecting");
            return NULL; // still connecting
        }
        if(pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))){
            DBG("err/hup/etc -> reset");
            ssl_reconn_reset(rc);
            return NULL;
        }
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        if(getsockopt(rc->fd, SOL_SOCKET, SO_ERROR, &so_err, &len) < 0 || so_err != 0){
            DBG("getsockopt() err -> reset");
            ssl_reconn_reset(rc);
            return NULL;
        }
        rc->ssl = SSL_new(ctx);
        if(!rc->ssl){
            DBG("SSL_new err -> reset");
            ssl_reconn_reset(rc);
            return NULL;
        }
        SSL_set_fd(rc->ssl, rc->fd);
        rc->start_time = now;
        rc->state = RECONN_SSL_HANDSHAKE;
        // fallthrough
        //  to start handshake immediately

    case RECONN_SSL_HANDSHAKE:
        if(now - rc->start_time > G.acc_timeout){
            LOGWARN("SSL handshake timeout");
            ssl_reconn_reset(rc);
            return NULL;
        }
        DBG("RECONN_SSL_HANDSHAKE");
        ERR_clear_error();
        int ret = SSL_connect(rc->ssl);
        if(ret == 1){
            SSL *ready = rc->ssl;
            rc->ssl = NULL;
            rc->fd = -1;
            rc->state = RECONN_IDLE;
            DBG("SSL connection restored");
            LOGMSG("SSL connection restored");
            return ready;
        }
        int err = SSL_get_error(rc->ssl, ret);
        if(err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE){
            DBG("Still connected");
            return NULL;
        }
        unsigned long e = ERR_get_error();
        LOGWARN("SSL_connect() failed (ssl_err=%d): %s", err, e ? ERR_error_string(e, NULL) : "no details");
        DBG("SSL_connect() error");
        ssl_reconn_reset(rc);
        return NULL;
    }
    return NULL;
}
#endif

static SSL_CTX* InitCTX(void){
    const SSL_METHOD *method =
#ifdef CLIENT
        TLS_client_method();
#else
        TLS_server_method();
#endif
    SSL_CTX *ctx = SSL_CTX_new(method);
    if(!ctx){
        LOGERR("Can't create SSL context");
        ERRX("SSL_CTX_new()");
    }
    if(!SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION)){
        LOGERR("Can't set minimum TLS protocol version");
        ERRX("SSL_CTX_set_min_proto_version()");
    }
    if(SSL_CTX_load_verify_locations(ctx, G.ca, NULL) != 1){
        LOGERR("Could not set the CA file location\n");
        ERRX("Could not set the CA file location\n");
    }
#ifdef SERVER
    STACK_OF(X509_NAME) *cert_names = SSL_load_client_CA_file(G.ca);
    if(!cert_names){
        LOGERR("Could not load client CA file %s", G.ca);
        ERRX("SSL_load_client_CA_file()");
    }
    SSL_CTX_set_client_CA_list(ctx, cert_names);
#endif
    if(SSL_CTX_use_certificate_file(ctx, G.cert, SSL_FILETYPE_PEM) <= 0){
        ERR_print_errors_fp(stderr);
        LOGERR("Can't use SSL certificate %s", G.cert);
        ERRX("Can't use SSL certificate %s", G.cert);
    }
    if(SSL_CTX_use_PrivateKey_file(ctx, G.key, SSL_FILETYPE_PEM) <= 0){
        ERR_print_errors_fp(stderr);
        LOGERR("Can't use SSL key %s", G.key);
        ERRX("Can't use SSL key %s", G.key);
    }
    if(!SSL_CTX_check_private_key(ctx)){
        ERR_print_errors_fp(stderr);
        LOGERR("Private key does not match the public certificate\n");
        ERRX("Private key does not match the public certificate\n");
    }
    // allow partial writing
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
#ifdef SERVER
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
    SSL_CTX_set_options(ctx, SSL_OP_IGNORE_UNEXPECTED_EOF); // treat unexpected EOF as regular disconnection
#else
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
#endif
    SSL_CTX_set_verify_depth(ctx, 1);
    return ctx;
}

int open_socket(){
    FNAME();
    SSL_library_init();
    SSL_CTX *ctx = InitCTX();
#ifdef SERVER
    int fd = OpenConn(atoi(G.port));
    if(G.emulmode) set_emulation_mode();
    if(!motors_open(G.serialpath, G.serialspeed)){
        LOGERR("Can't open %s @%d", G.serialpath, G.serialspeed);
        WARNX("Can't open %s @%d", G.serialpath, G.serialspeed);
        close(fd);
        SSL_CTX_free(ctx);
        return 1;
    }
    DBG("Motors opened: Stop them");
    motors_stop();
    DBG("Inhibit");
    io_set_relays(0);
    io_relay_on(RELAY_BLOCK_MOTORS);
    serverproc(ctx, fd);
    close(fd);
#else
    if(G.terminal) terminal(ctx);
    else clientproc(ctx);
#endif
    SSL_CTX_free(ctx);
    return 0;
}

static int geterrcode(SSL *ssl, int errcode){
    int sslerr = SSL_get_error(ssl, errcode);
    if(SSL_ERROR_WANT_READ == sslerr || SSL_ERROR_WANT_WRITE == sslerr) return 0;
    if(sslerr == SSL_ERROR_ZERO_RETURN) return -1;
    int sd = SSL_get_fd(ssl);
    LOGERR("SSL error %d @client %d", sslerr, sd);
    WARNX("SSL error %d @client %d", sslerr, sd);
    return -1;
}

int read_string(SSL *ssl, char *buf, int l){
    if(!ssl || !buf || l < 1) return 0;
    ERR_clear_error();
    int bytes = SSL_peek(ssl, buf, l);
    if(bytes < 1) return geterrcode(ssl, bytes);
    char *eol = memchr(buf, '\n', bytes);
    if(!eol){
        if(bytes == l) SSL_read(ssl, buf, l); // string length is too large
        ERR_clear_error();
        return 0;
    }
    l = eol - buf + 1;
    char *ptr = buf;
    int total = 0;
    while(l){
        ERR_clear_error();
        bytes = SSL_read(ssl, ptr, l);
        if(bytes <= 0) return geterrcode(ssl, bytes);
        l -= bytes;
        ptr += bytes;
        total += bytes;
    }
    if(total > 0) buf[total - 1] = 0;
    return total;
}

int write_string(SSL *ssl, char *buf){
    double t0 = sl_dtime();
    int l = strlen(buf);
    while(sl_dtime() - t0 < G.acc_timeout && l > 0){
        ERR_clear_error();
        int written = SSL_write(ssl, buf, l);
        if(written <= 0){
            int err = SSL_get_error(ssl, written);
            if(err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE){
                usleep(10000);
                continue;
            }
            return FALSE;
        }
        buf += written;
        l -= written;
        if(l) usleep(10000);
    }
    if(l > 0) return FALSE;
    return TRUE;
}
