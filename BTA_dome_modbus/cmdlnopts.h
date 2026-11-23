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

// default PID filename:
#ifndef DEFAULT_PIDFILE
    #ifdef SERVER
        #define DEFAULT_PIDFILE "/tmp/domeserver.pid"
    #else
        #define DEFAULT_PIDFILE "/tmp/domeclt.pid"
    #endif
#endif
#ifndef DEFAULT_PORT
#define DEFAULT_PORT    "4444"
#endif

/*
 * here are some typedef's for global data
 */
typedef struct{
    int emulmode;           // emulation mode: don't check server & run in model mode
    double acc_timeout;     // network timeout, s
    char *pidfile;          // name of PID file
    char *logfile;          // logging to this file
    char *cert;             // sertificate
    char *key;              // key
    char *port;             // port number
    int verbose;            // logfile verbose level
    char *ca;               // ca
    char *backupdev;        // backup RS-485 device path (e.g. /dev/ttyS1)
    int backupspeed;        // backup RS-485 baudrate (e.g. 9600)
    char *backupfmt;        // backup RS-485 format (e.g. 8E2)
#ifdef SERVER
    int serialspeed;        // speed of serial device
    char *serialpath;       // path to RS-485 device
    char *motlogdir;        // directory to store motor logs
    int io_ID;              // ID of IO board (relays/inputs)
#endif
#ifdef CLIENT
    int terminal;           // run client in terminal mode
    double speedchk_interval;// interval of motors' speed checking (resend command if don't reach yet)
    char *serverhost;       // server IP address
    double T_sync_lost;     // "lost synchronization" timeout, s
    double reconn_timeout;  // socket reconnect interval, s
#endif
} glob_pars;

extern glob_pars G;

void parse_args(int argc, char **argv);

