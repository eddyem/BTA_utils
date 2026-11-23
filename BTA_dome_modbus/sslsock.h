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

#pragma once

#include <arpa/inet.h>  // inet_ntop
#include <fcntl.h>
#include <netdb.h>      // addrinfo
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <usefull_macros.h>

#if ! defined CLIENT && ! defined SERVER
#error "Define CLIENT or SERVER before including this file"
#endif
#if defined CLIENT && defined SERVER
#error "Both CLIENT and SERVER defined"
#endif

#define BACKLOG     10

// length of string buffer for in/out argument `value` (for handlers)
#define IOBUF_LEN   256

int open_socket();
int read_string(SSL *ssl, char *buf, int l);
int write_string(SSL *ssl, char *buf);

sl_tty_t *open_backup_tty();

#ifdef CLIENT
typedef enum {
    RECONN_IDLE = 0,
    RECONN_TCP_CONNECTING,
    RECONN_SSL_HANDSHAKE
} reconn_state_e;

typedef struct {
    reconn_state_e state;
    int fd;
    SSL *ssl;
    double start_time;
    double last_attempt;
} ssl_reconn_t;

void ssl_reconn_reset(ssl_reconn_t *rc);
SSL *ssl_reconn_step(SSL_CTX *ctx, ssl_reconn_t *rc);
#endif
