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
#include <float.h>
#include <signal.h>
#include <usefull_macros.h>

#include "bta_shdata.h"
#include "client.h"
#include "cmdlnopts.h"
#include "daemon.h"
#include "handlers_list.h"
#include "motors.h"
#include "sslsock.h"

#define NEW_HANDLER(name, unused)  \
static const char* _U_ cmd_ ## name = STR(name);
HANDLERS_LIST()
#undef NEW_HANDLER

static const char *Ecodes[RESULT_SILENCE] = {
    [RESULT_OK] = "OK",
    [RESULT_BADVAL] = "BADVAL",
    [RESULT_BADKEY] = "BADKEY",
    [RESULT_FAIL] = "FAIL",
};

typedef enum{
    ARG_TYPE_INT,
    ARG_TYPE_DOUBLE
} arg_type_t;

typedef struct{
    union{
        double d;
        int64_t i;
    };
    arg_type_t type;
} value_t;

typedef struct{
    SSL *ssl;
    sl_tty_t *tty;
    sl_ringbuffer_t *tty_rb;
} conn_state_t;

static motor_state_t CommonState = {0};
static motor_state_t MotorState[MOTORS_AMOUNT] = {0};
static double set_speed = 0.;

static void drop_ssl(conn_state_t *conn){
    if(!conn || !conn->ssl) return;
    int fd = SSL_get_fd(conn->ssl);
    if(SSL_is_init_finished(conn->ssl)) SSL_shutdown(conn->ssl);
    SSL_free(conn->ssl);
    if(fd >= 0) close(fd);
    conn->ssl = NULL;
    ERR_clear_error();
    if(!isrunning) return;
    if(conn->tty){
        LOGWARN("SSL connection lost, switching to backup RS-485 channel");
        WARNX("SSL connection lost, switching to backup RS-485 channel");
    }else{
        LOGERR("SSL connection lost and no backup RS-485 configured");
        WARNX("SSL connection lost and no backup RS-485 configured");
    }
}

static int SSL_nbread(conn_state_t *conn, char *buf, int bufsz){
    if(!conn->ssl) return -1;
    struct pollfd fds = { .fd = SSL_get_fd(conn->ssl), .events = POLLIN };
    if(poll(&fds, 1, 1) < 0){
        LOGWARN("SSL_nbread(): poll() failed");
        return 0;
    }
    if(fds.revents & (POLLHUP | POLLERR | POLLNVAL)) return -1;
    if((fds.revents & POLLIN) || SSL_pending(conn->ssl) > 0){
        return read_string(conn->ssl, buf, bufsz);
    }
    return 0;
}

static int TTY_nbread(conn_state_t *conn, char *buf, int bufsz){
    if(!conn->tty || !conn->tty_rb) return -1;
    int n = sl_tty_read(conn->tty);
    if(n > 0){
        if(sl_RB_freesize(conn->tty_rb) < (size_t)n) sl_RB_clearbuf(conn->tty_rb);
        sl_RB_write(conn->tty_rb, (uint8_t*)conn->tty->buf, n);
    }
    ssize_t l = sl_RB_readline(conn->tty_rb, buf, bufsz);
//    if(l > 0) DBG("Got %zd bytes over serial", l);
    return (l > 0) ? (int)l : 0;
}

static int transport_write(conn_state_t *conn, char *buf){
    if(conn->ssl){
        if(write_string(conn->ssl, buf)) return TRUE;
        drop_ssl(conn);
        DBG("SSL dropped");
        // Fall through to backup TTY immediately if available
    }
    if(conn->tty){
        // Flush stale bytes before sending new request on half-duplex RS-485
        while(sl_tty_read(conn->tty) > 0);
        sl_RB_clearbuf(conn->tty_rb);
        size_t len = strlen(buf);
        return (sl_tty_write(conn->tty->comfd, buf, len) == 0);
    }
    return FALSE;
}

static int transport_nbread(conn_state_t *conn, char *buf, int bufsz){
    if(conn->ssl){
        int l = SSL_nbread(conn, buf, bufsz);
        if(l < 0){
            drop_ssl(conn);
            return -1;
        }
//        if(l > 0) DBG("Got %d bytes over SSL", l);
        return l;
    }
    if(conn->tty){
        return TTY_nbread(conn, buf, bufsz);
    }
    return -1;
}

static sl_sock_hresult_e send_motor_command(conn_state_t *conn, const char *cmd, value_t *setter, value_t *getter){
    char buf[IOBUF_LEN], ibuf[IOBUF_LEN]; // command and input buffers
    if(!conn || (!conn->ssl && !conn->tty) || !cmd) return RESULT_FAIL;
    int l;
    if(setter){
        if(setter->type == ARG_TYPE_INT){
            l = snprintf(buf, IOBUF_LEN-1, "%s=%" PRId64 "\n", cmd, setter->i);
        }else{
            l = snprintf(buf, IOBUF_LEN-1, "%s=%g\n", cmd, setter->d);
        }
    }else l = snprintf(buf, IOBUF_LEN-1, "%s\n", cmd);
    if(l < 0 || l >= IOBUF_LEN) return RESULT_FAIL;
    buf[l] = 0;
    int retried_tty = FALSE;
retry_cmd:
    if(!transport_write(conn, buf)) return RESULT_FAIL;

    double t0 = sl_dtime();
    // increase timeout when working over RS-485
    double timeout = conn->ssl ? G.acc_timeout : (G.acc_timeout * 2.5);
    while(sl_dtime() - t0 < timeout){
        l = transport_nbread(conn, ibuf, IOBUF_LEN-1);
        if(l == 0) continue;
        else if(l < 0){
            if(!retried_tty && conn->tty){ // can't read answer by main socket -> try backup channel
                retried_tty = TRUE;
                goto retry_cmd;
            }
            return RESULT_FAIL;
        }
        ibuf[l] = 0;
        char key[SL_KEY_LEN] = {0}, val[SL_VAL_LEN] = {0};
        int got = sl_get_keyval(ibuf, key, val);
        if(got == 0) continue;
        if((setter && got == 2) || (getter && got == 1)) continue;
        if(!getter){
            if(got == 2) continue;
            for(int i = 0; i < RESULT_SILENCE; ++i){
                if(0 == strcmp(key, Ecodes[i])) return i;
            }
        }else{
            if(got == 1) continue;
            if(strcmp(cmd, key)) continue;
            if(getter->type == ARG_TYPE_INT){
                long long ll;
                if(!sl_str2ll(&ll, val)) continue;
                getter->i = (int64_t) ll;
            }else{
                double d;
                if(!sl_str2d(&d, val)) continue;
                getter->d = d;
            }
            return RESULT_OK;
        }
    }
    // If timed out on SSL (e.g. blackholed by firewall), drop SSL immediately and retry via RS-485
    if(conn->ssl){
        DBG("Lost SSL connection");
        drop_ssl(conn);
        if(!retried_tty && conn->tty){
            retried_tty = TRUE;
            goto retry_cmd;
        }
    }
    DBG("Command '%s' timeout/failed", cmd);
    return RESULT_FAIL;
}

static void sendACSmessage(int level, const char *msg){
    char buf[100];
    buf[0] = (char) level;
    size_t l = snprintf(buf+1, 98, "%s", msg);
    if(l >= 98) buf[99] = 0;
    SendMessage(buf);
}

static void stop_all(conn_state_t *conn){
    int ntries = 0;
    while(ntries < 5){
        if(RESULT_OK == send_motor_command(conn, cmd_stop, NULL, NULL)) break;
        ++ntries;
        usleep(100000);
    }
    if(ntries >= 5){
        LOGERR("Can't run emergency motor's stopping!");
    }else{
        Dome_Speed = D_Off;
        set_speed = 0.;
        speedSEWD = 0.;
    }
}

static int chkm(conn_state_t *conn, int motno){
    value_t Ival = {.type = ARG_TYPE_INT, .i = motno};
    value_t Dval = {.type = ARG_TYPE_DOUBLE};
    if(RESULT_OK != send_motor_command(conn, cmd_motnum, &Ival, NULL)) return -1;
    if(RESULT_OK != send_motor_command(conn, cmd_motstatus, NULL, &Ival)) return -1;
    MotorState[motno].status = (int) Ival.i;
    if(RESULT_OK != send_motor_command(conn, cmd_motspeed, NULL, &Dval)) return 0;
    MotorState[motno].speed = Dval.d;
    if(RESULT_OK != send_motor_command(conn, cmd_motcurrent, NULL, &Dval)) return 0;
    MotorState[motno].current = Dval.d;
    return 1;
}

static int check_motor(conn_state_t *conn, int motno){
    DBG("Check motor #%d", motno);
    if(!conn || motno < 0 || motno >= MOTORS_AMOUNT) return FALSE;
    int ret = chkm(conn, motno);
    if(ret < 0){
        ret = FALSE;
        MotorState[motno].status = MOT_ERROR;
    }
    if(motno != MOTORS_AMOUNT - 1) return ret;
    int status = 0, N = 0;
    double speed = 0., current = 0.;
    static int warnsent[MOTORS_AMOUNT] = {0};
    for(int i = 0; i < MOTORS_AMOUNT; ++i){
        int s = MotorState[i].status;
        if(s == MOT_OFF) continue;
        if(s == MOT_ERROR){
            if(!warnsent[i]){
                char buf[90];
                snprintf(buf, 89, "Dome: Error in motor %d!", i+1);
                sendACSmessage(MesgWarn, buf);
                warnsent[i] = 1;
            }
            //s = MotorState[i].status = MOT_OFF;
        }else warnsent[i] = 0;
        if(status < s) status = s;
        if(s == MOT_RUN){
            speed += MotorState[i].speed;
            current += MotorState[i].current;
            ++N;
        }
    }
    if(N){
        speed /= (double)N;
        current /= (double)N;
    }
    if(status == MOT_OFF && CommonState.status != MOT_OFF){
        sendACSmessage(MesgFault, "Dome: All motors are disconnected!");
    }else if(status != MOT_OFF && CommonState.status == MOT_OFF){
        sendACSmessage(MesgInfor, "Dome: Start motors!");
    }
    CommonState.status = status;
    CommonState.speed = speed;
    CommonState.current = current;
    return ret;
}

// reset users's command
static void reset_dome_command(conn_state_t *conn, const char *reason, int send_stop){
    if(send_stop && conn) send_motor_command(conn, cmd_stop, NULL, NULL);
    if(reason) sendACSmessage(MesgFault, reason);
    Dome_Speed = D_Off;
    set_speed = 0.;
    speedSEWD = 0.;
}

static void chk_dome_speed(conn_state_t *conn){
    static int old_state = D_Off;
    static double tlast = 0.;
    static int command_active = FALSE; // ==TRUE if server got user's command

    int new_state = Dome_Speed;
    if(D_Locked) new_state = D_Off;

    int state_changed = (new_state != old_state);
    if(state_changed){
        command_active = FALSE;
        switch(new_state){
            case D_Lplus:  set_speed = LSpeed; break;
            case D_Lminus: set_speed = -LSpeed; break;
            case D_Mplus:  set_speed = MSpeed; break;
            case D_Mminus: set_speed = -MSpeed; break;
            case D_Hplus:  set_speed = HSpeed; break;
            case D_Hminus: set_speed = -HSpeed; break;
            default: break;
        }
        old_state = new_state;
    }

    speedSEWD = set_speed;
    value_t Dval = {.type = ARG_TYPE_DOUBLE, .d = 0.};
    value_t Ival = {.type = ARG_TYPE_INT, .i = 0};

    if(new_state == D_Off){
        command_active = FALSE;
        if(!state_changed && fabs(CommonState.speed) <= SPEED_TOLERANCE &&
            sl_dtime() - tlast < G.speedchk_interval) return;
        if(RESULT_OK == send_motor_command(conn, cmd_speed, NULL, &Dval)){
            if(fabs(Dval.d) > SPEED_TOLERANCE || fabs(CommonState.speed) > SPEED_TOLERANCE){
                stop_all(conn);
            }
            tlast = sl_dtime();
        }
        return;
    }

    // check error state
    if(command_active && CommonState.status == MOT_ERROR){
        LOGERR("Motor fault (MOT_ERROR) detected while dome is moving; stopping all drives");
        reset_dome_command(conn, "Dome: ERROR state!", TRUE);
        old_state = D_Off;
        command_active = FALSE;
        tlast = sl_dtime();
        return;
    }

    if(!state_changed && command_active &&
        fabs(CommonState.speed - set_speed) <= SPEED_TOLERANCE &&
        sl_dtime() - tlast < G.speedchk_interval){
        return;
    }

    if(!state_changed && sl_dtime() - tlast < G.speedchk_interval) return;

    if(RESULT_OK == send_motor_command(conn, cmd_forbidden, NULL, &Ival)){
        if(Ival.i){
            LOGWARN("Dome movement forbidden by interlock/relay");
            reset_dome_command(conn, "Dome: moving is blocking", TRUE);
            old_state = D_Off;
            command_active = FALSE;
            tlast = sl_dtime();
            return;
        }
    }

    // check speed set
    int need2set = state_changed;
    if(RESULT_OK == send_motor_command(conn, cmd_speed, NULL, &Dval)){
        if(!state_changed && command_active && fabs(Dval.d) <= SPEED_TOLERANCE){
            LOGWARN("Server setpoint was reset to 0 externally; syncing SHM Dome_Speed = D_Off");
            reset_dome_command(NULL, "Dome: external stop", FALSE);
            old_state = D_Off;
            command_active = FALSE;
            tlast = sl_dtime();
            return;
        }
        if(fabs(Dval.d - set_speed) > SPEED_TOLERANCE) need2set = TRUE;
    }

    if(need2set){
        Dval.d = set_speed;
        if(RESULT_OK == send_motor_command(conn, cmd_speed, &Dval, NULL)){
            command_active = TRUE;
        }else{
            LOGWARN("Server rejected speed command (no working motors)");
            reset_dome_command(NULL, "Dome: error moving", FALSE);
            old_state = D_Off;
            command_active = FALSE;
        }
    }
    tlast = sl_dtime();
}

static int process_system(conn_state_t *conn){
    static int curMotNo = -1;
    static double last_mtime_change = -1., oldtime = -1.;
    if(curMotNo == -1){
        curMotNo = 0;
        DBG("First run");
        return TRUE;
    }
    static int brokenshmctr = 0;
    if(fabs(M_time - oldtime) > 0.){
        oldtime = M_time;
        last_mtime_change = sl_dtime();
    }else if(sl_dtime() - last_mtime_change > G.T_sync_lost || !check_shm_block(&sdat)){
        DBG("M_time=%g", M_time);
        if(brokenshmctr == 0) LOGERR("Stalled or broken SHM block");
        WARNX("Stalled or broken SHM block; (M_time - curtime) = %g", M_time - oldtime);
        if(++brokenshmctr < 10) return TRUE;
        return FALSE;
    }else brokenshmctr = 0;

    static int modelused = FALSE;
    if(!G.emulmode){
        if(UseModel == FullModel){
            if(!modelused){
                LOGWARN("Server is in model mode");
                modelused = TRUE;
                stop_all(conn);
            }
            return TRUE;
        }else modelused = FALSE;
        static int serverisdead = FALSE;
        if(ServPID <= 0 || kill(ServPID, 0) < 0){
            WARNX("Main server is dead");
            if(!serverisdead){
                LOGERR("Main server is dead");
                serverisdead = TRUE;
                return FALSE;
            }
            return FALSE;
        }else serverisdead = FALSE;
    }
    if(check_motor(conn, curMotNo)){
        if(curMotNo == indexSEWD){
            DBG("Checked selected motor %d", curMotNo);
            motor_state_t *st = &MotorState[curMotNo];
            statusSEWD = st->status;
            vel_SEWD = st->speed;
            currentSEWD = st->current;
        }
    }
    if(++curMotNo >= MOTORS_AMOUNT) curMotNo = 0;
    chk_dome_speed(conn);
    return TRUE;
}

// main client process
void clientproc(SSL_CTX *ctx){
    FNAME();
    char buf[1024];
    conn_state_t conn = {0};
    ssl_reconn_t reconn = { .fd = -1, .state = RECONN_IDLE };

    conn.tty = open_backup_tty();
    if(conn.tty) conn.tty_rb = sl_RB_new(IOBUF_LEN * 4);

    // Kick off first non-blocking connection attempt immediately
    conn.ssl = ssl_reconn_step(ctx, &reconn);
    // wait until connection established
    double t0 = sl_dtime();
    while(sl_dtime() - t0 < G.reconn_timeout){
        conn.ssl = ssl_reconn_step(ctx, &reconn);
        if(conn.ssl) break;
        usleep(100000);
    }
    if(!conn.ssl && reconn.state == RECONN_IDLE){
        if(conn.tty) LOGWARN("Initial SSL connect failed, using backup RS-485 channel");
        else LOGERR("Initial SSL connect failed and no backup RS-485 configured");
    }

    sdat.mode |= 0200;
    sdat.atflag = 0;
    if(!get_shm_block(&sdat, ClientSide)){
        LOGERR("Can't get SHM block");
        ERRX("Can't get SHM block");
    }
    get_cmd_queue(&mcmd, ClientSide);
    get_cmd_queue(&ocmd, ClientSide);
    get_cmd_queue(&ucmd, ClientSide);
    DomeSEW_N = MOTORS_AMOUNT;

    while(isrunning){
        // Advance non-blocking SSL reconnection state machine
        if(!conn.ssl && G.serverhost){
            double t0 = sl_dtime();
            while(sl_dtime() - t0 < 0.2){ // wait 200ms for reconnection
                conn.ssl = ssl_reconn_step(ctx, &reconn);
                if(conn.ssl){
                    LOGMSG("SSL connection restored");
                    DBG("Restored ssl connection");
                    break;
                }
                usleep(10000);
            }
        }
        if(conn.ssl || conn.tty){
            if(!process_system(&conn)){
                LOGERR("System/SHM error");
                WARNX("ERROR!");
                break;
            }
        }

        int bytes = transport_nbread(&conn, buf, sizeof(buf)-1);
        if(bytes > 0){
            buf[bytes] = 0;
            LOGDBG("Received: \"%s\"", buf);
        }
        usleep(10000);
    }

    DBG("Quit");
    if(conn.ssl || conn.tty) stop_all(&conn); // send stopping command before closing SSL
    close_shm_block(&sdat);
    ssl_reconn_reset(&reconn);
    if(conn.ssl) drop_ssl(&conn);
    if(conn.tty_rb) sl_RB_delete(&conn.tty_rb);
    if(conn.tty) sl_tty_close(&conn.tty);
}

// interactive terminal
void terminal(SSL_CTX *ctx){
    FNAME();
    char buf[1024], *lptr = NULL;
    size_t N = 0;
    conn_state_t conn = {0};
    ssl_reconn_t reconn = { .fd = -1, .state = RECONN_IDLE };
    conn.tty = open_backup_tty();
    if(conn.tty) conn.tty_rb = sl_RB_new(IOBUF_LEN * 4);
    if(G.serverhost){
        conn.ssl = ssl_reconn_step(ctx, &reconn);
    }
    if(!conn.ssl && reconn.state == RECONN_IDLE && !conn.tty){
        ERRX("Neither SSL server nor backup TTY is available");
    }
    int printed = FALSE;
    double await_reply_since = 0.;
    char last_cmd[256] = {0};

    while(isrunning){
        if(!conn.ssl && G.serverhost){
            conn.ssl = ssl_reconn_step(ctx, &reconn);
            if(conn.ssl){
                green("\n[SSL connection restored]\n");
                printed = FALSE;
            }
        }
        if(!printed){
            if(conn.ssl) printf("SSL> ");
            else if(conn.tty) printf("RS485> ");
            else printf("(connecting...)> ");
            fflush(stdout);
            printed = TRUE;
        }
        if(sl_canread(0)){
            ssize_t L = getline(&lptr, &N, stdin);
            if(L < 0){
                isrunning = FALSE;
                break; // ctrl+D
            }
            if(L > 0){
                if(!conn.ssl && !conn.tty){
                    WARNX("Not connected yet");
                    printed = FALSE;
                }else{
                    int was_ssl = (conn.ssl != NULL);
                    if(!transport_write(&conn, lptr)){
                        WARNX("Write failed");
                        printed = FALSE;
                    }else if(was_ssl && conn.ssl){
                        // Remember command in case SSL drops silently while awaiting reply
                        snprintf(last_cmd, sizeof(last_cmd), "%s", lptr);
                        await_reply_since = sl_dtime();
                    }
                }
            }
        }
        int bytes = 0;
        while((bytes = transport_nbread(&conn, buf, sizeof(buf)-1)) > 0){
            buf[bytes] = 0;
            printf("< %s\n", buf);
            await_reply_since = 0.; // reply received
            usleep(10000);
            printed = FALSE;
        }
        // Check if SSL timed out waiting for reply (e.g. blackholed by firewall)
        if(conn.ssl && await_reply_since > 0. && (sl_dtime() - await_reply_since > G.acc_timeout)){
            await_reply_since = 0.;
            drop_ssl(&conn);
            red("\n[SSL reply timeout -> switching to RS485]\n");
            if(conn.tty) transport_write(&conn, last_cmd);
            printed = FALSE;
        }
        usleep(10000);
    }
    DBG("Quit");
    FREE(lptr);
    ssl_reconn_reset(&reconn);
    if(conn.ssl) drop_ssl(&conn);
    if(conn.tty_rb) sl_RB_delete(&conn.tty_rb);
    if(conn.tty) sl_tty_close(&conn.tty);
}
