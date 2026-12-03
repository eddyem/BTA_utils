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

#include <arpa/inet.h>
#include <assert.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <usefull_macros.h>

#include "cmdlnopts.h"


/*
 * here are global parameters initialisation
 */
static int help;
static char *conffile = NULL;

#ifdef SERVER
#define DEFCERT     "server_cert.pem"
#define DEFKEY      "server_key.pem"
#else
#define DEFCERT     "client_cert.pem"
#define DEFKEY      "client_key.pem"
#endif
#define DEFCA       "ca_cert.pem"
// default global parameters
glob_pars G = {
    .pidfile = DEFAULT_PIDFILE,
    .port = DEFAULT_PORT,
    .cert = DEFCERT,
    .key = DEFKEY,
    .ca = DEFCA,
    .acc_timeout = 5.,
    .backupspeed = 9600,
    .backupfmt = "8N1",
#ifdef CLIENT
    .T_sync_lost = 5.,
    .speedchk_interval = 10.,
    .reconn_timeout = 10.,
#endif
#ifdef SERVER
    .io_ID = -1, // no IO board
    .motlogdir = "/tmp",
#endif
};

/*
 * Define command line options by filling structure:
 *  name        has_arg     flag    val     type        argptr              help
*/
static sl_option_t cmdlnopts[] = {
    // common options
    {"help",        NO_ARGS,    NULL,   'h',    arg_int,    APTR(&help),            _("show this help")},
    {"logfile",     NEED_ARG,   NULL,   'l',    arg_string, APTR(&G.logfile),       _("file to save logs")},
    {"pidfile",     NEED_ARG,   NULL,   'P',    arg_string, APTR(&G.pidfile),       _("pidfile (default: " DEFAULT_PIDFILE ")")},
    {"certificate", NEED_ARG,   NULL,   'c',    arg_string, APTR(&G.cert),          _("path to SSL certificate (default: " DEFCERT ")")},
    {"key",         NEED_ARG,   NULL,   'k',    arg_string, APTR(&G.key),           _("path to SSL key (default: " DEFKEY ")")},
    {"port",        NEED_ARG,   NULL,   'p',    arg_string, APTR(&G.port),          _("port to open (default: " DEFAULT_PORT ")")},
    {"verbose",     NO_ARGS,    NULL,   'v',    arg_none,   APTR(&G.verbose),       _("increase log verbose level")},
    {"ca",          NEED_ARG,   NULL,   'a',    arg_string, APTR(&G.ca),            _("path to SSL ca - base cert (default:" DEFCA ")")},
    {"timeout",     NEED_ARG,   NULL,   't',    arg_double, APTR(&G.acc_timeout),   _("network timeout, s (default: 5)")},
    {"conffile",    NEED_ARG,   NULL,   'C',    arg_string, APTR(&conffile),        _("configuration file")},
    {"backupdev",   NEED_ARG,   NULL,   'b',    arg_string, APTR(&G.backupdev),     _("backup RS-485 device path (e.g. /dev/ttyS1)")},
    {"backupspeed", NEED_ARG,   NULL,   'B',    arg_int,    APTR(&G.backupspeed),   _("backup RS-485 speed (default: 9600)")},
    {"backupfmt",   NEED_ARG,   NULL,   'F',    arg_string, APTR(&G.backupfmt),     _("backup RS-485 format (e.g. 8E2, default: 8N1)")},
#ifdef SERVER
    {"emulation",   NO_ARGS,    NULL,   'e',    arg_int,    APTR(&G.emulmode),      _("run server in emulation mode")},
    {"serialdev",   NEED_ARG,   NULL,   'd',    arg_string, APTR(&G.serialpath),    _("path to Modbus RS-485 device")},
    {"serialspeed", NEED_ARG,   NULL,   's',    arg_int,    APTR(&G.serialspeed),   _("speed of Modbus serial device")},
    {"mldir",       NEED_ARG,   NULL,   'D',    arg_string, APTR(&G.motlogdir),     _("directory to store motor logs (default: /tmp)")},
    {"ioid",        NEED_ARG,   NULL,   'i',    arg_int,    APTR(&G.io_ID),         _("I/O board modbus ID")},
#endif
#ifdef CLIENT
    {"mottmout",    NEED_ARG,   NULL,   'M',    arg_double, APTR(&G.speedchk_interval), _("interval of motor's speed checking, s (default: 10)")},
    {"server",      NEED_ARG,   NULL,   's',    arg_string, APTR(&G.serverhost),    _("server node, IP:port")},
    {"lostsync",    NEED_ARG,   NULL,   'L',    arg_double, APTR(&G.T_sync_lost),   _("\"lost synchronization\" timeout, s (default: 5)")},
    {"emulation",   NO_ARGS,    NULL,   'e',    arg_int,    APTR(&G.emulmode),      _("run client even in emulation mode")},
    {"terminal",    NO_ARGS,    NULL,   'T',    arg_int,    APTR(&G.terminal),      _("run client in terminal mode")},
    {"reconn",      NEED_ARG,   NULL,   'R',    arg_double, APTR(&G.reconn_timeout),_("socket reconnect timeout, s (default: 10)")},
#endif
    end_option
};

/**
 * Parse command line options and return dynamically allocated structure
 *      to global parameters
 * @param argc - copy of argc from main
 * @param argv - copy of argv from main
 */
void parse_args(int argc, char **argv){
    int i;
    char helpstring[1024];
    snprintf(helpstring, 1023, _("Usage: %%s [args]\n\n\tWhere args are:\n"));
    // format of help: "Usage: progname [args]\n"
    sl_helpstring(helpstring);
    // make copy of argv for twice parsing
    int argc_copy = argc;
    char **argv_copy = MALLOC(char*, argc + 1);
    memcpy(argv_copy, argv, (argc + 1) * sizeof(char*));
    // parse arguments
    sl_parseargs(&argc_copy, &argv_copy, cmdlnopts);
    if(help) sl_showhelp(-1, cmdlnopts);
    if(argc_copy > 0){
        red(_("Ignored options:\n"));
        for (i = 0; i < argc; i++)
            printf("\t%s\n", argv[i]);
    }
    if(conffile){
        int n = sl_conf_readopts(conffile, cmdlnopts);
        if(n < 0) ERRX(_("Can't read config file %s"), conffile);
        else if(n == 0) WARNX(_("Empty config file %s"), conffile);
        sl_parseargs(&argc, &argv, cmdlnopts);
    }
    // convert paths to certificates into absolute form
    char *rp = NULL;
    if(G.cert && (rp = realpath(G.cert, NULL))) G.cert = rp; // ralpath(, NULL) calls `malloc`
    if(G.key  && (rp = realpath(G.key,  NULL))) G.key  = rp;
    if(G.ca   && (rp = realpath(G.ca,   NULL))) G.ca   = rp;
    if(!G.cert) ERRX("Certificate path not specified");
    FILE *f = fopen(G.cert, "r");
    if(!f) ERR("Can't open certificate file %s", G.cert);
    fclose(f);
    if(!G.key) ERRX("Certificate key path not specified");
    f = fopen(G.key, "r");
    if(!f) ERR("Can't open certificate key file %s", G.key);
    fclose(f);
    if(!G.ca) ERRX("Base certificate path not specified");
    f = fopen(G.ca, "r");
    if(!f) ERR("Can't open base certificate file %s", G.ca);
    fclose(f);
    if(G.backupdev){
        if(access(G.backupdev, R_OK | W_OK)){
            ERR(_("Cannot access backup RS-485 device '%s'"), G.backupdev);
        }
        if(G.backupspeed <= 0){
            ERRX(_("Invalid backup RS-485 speed: %d"), G.backupspeed);
        }
        sl_tty_t *tmp_tty = sl_tty_new(G.backupdev, G.backupspeed, 64);
        if(!tmp_tty){
            ERRX(_("Failed to allocate TTY descriptor for '%s'"), G.backupdev);
        }
        if(!sl_tty_setformat(tmp_tty, G.backupfmt)){
            sl_tty_close(&tmp_tty);
            ERRX(_("Invalid backup RS-485 format: '%s' (expected e.g. 8E2 or 8N1)"), G.backupfmt);
        }
        sl_tty_close(&tmp_tty);
    }
#ifdef CLIENT
    if(!G.serverhost && !G.backupdev){
        ERRX(_("Specify at least server IP (-s) or backup RS-485 device (-b)"));
    }
    if(G.serverhost){
        struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
        struct addrinfo *res = NULL;
        if(getaddrinfo(G.serverhost, NULL, &hints, &res) != 0 || !res){
            ERRX(_("Cannot resolve server address: '%s'"), G.serverhost);
        }
        char ipstr[INET_ADDRSTRLEN];
        struct sockaddr_in *ipv4 = (struct sockaddr_in *)res->ai_addr;
        if(!inet_ntop(AF_INET, &(ipv4->sin_addr), ipstr, sizeof(ipstr))){
            freeaddrinfo(res);
            ERRX(_("Invalid IPv4 address for '%s'"), G.serverhost);
        }
        freeaddrinfo(res);
        // Replace hostname (e.g. "localhost") with resolved numeric IPv4 (e.g. "127.0.0.1")
        G.serverhost = strdup(ipstr);
    }
    if(G.reconn_timeout < 1e-3){
        ERRX(_("Reconnect timeout (-R) must be at least 1ms"));
    }
#endif
}

