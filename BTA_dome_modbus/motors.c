/*
 * This file is part of the sslsosk project.
 * Copyright 2026 Edward V. Emelianov <edward.emelianoff@gmail.com>.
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

#include <limits.h>
#include <math.h>
#include <modbus/modbus.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "cmdlnopts.h"
#include "motors.h"
#include "esq770.h"
#include "io.h"

#if 0
Протокол (s - сеттер, g - getteer):
relay=xxx - (sg) команда реле
motnum=xx - (sg) получить сведения о двигателе с номером хх
(текущее состояние):
motstatus=xx - (g) состояние мотора
motspeed=xx - (g) реальная скорость
motcurrent=xx - (g) реальный ток
(для всех моторов):
speed=xx - (sg) уставка скорости
current=xx - (sg) уставка тока
#endif

// log file (speed, current) prefix
static char logprefix[MAX_LOGPREFIX_LEN + 1] = "motor";
static FILE *logF[MOTORS_AMOUNT] = {NULL};
static double Tstart = 0.;
static pthread_mutex_t logmutex = PTHREAD_MUTEX_INITIALIZER;

static modbus_t *modbus_ctx = NULL;
static motor_state_t motstates[MOTORS_AMOUNT] = {0};
// amount of working motors
static int n_working_motors = 0;

// mutex for flags, currentSet, speedSet, n_working_motors and motstates
static pthread_mutex_t statemutex = PTHREAD_MUTEX_INITIALIZER;

// set points
static double currentSet = DEFAULT_CURRENT, speedSet = 0.;
// flags for main routine
// TODO: add mutex or make flags atomic
static union{
    struct{
        uint32_t change_speed : 1;
        uint32_t change_current : 1;
        uint32_t stop : 1;
    };
    uint32_t all;
} flags = {0};

// emulation mode parameters
/*static struct{
    double tlast;

} emulpar = {0};*/

// current motor for status etc. getters (0..MOTORS_AMOUNT-1)
static int motindex = 0;

// close modbus connection
static void motors_close_m(){
    io_set_ctx(NULL); // do it before removing context
    if(modbus_ctx){
        modbus_close(modbus_ctx);
        modbus_free(modbus_ctx);
        modbus_ctx = NULL;
    }
    n_working_motors = 0;
}
static void motors_close_e(){ // stub for emulation mode
    n_working_motors = 0;
}

// open modbus @ given speed; return FALSE if failed
static int motors_open_m(const char *path, int speed){
    if(speed < 1200 || !path){
        WARNX("Point path and right speed");
        return FALSE;
    }
    if(modbus_ctx) motors_close_m();
    modbus_ctx = modbus_new_rtu(path, speed, 'E', 8, 1);
    if(!modbus_ctx){
        WARNX("Can't open device %s @ %d", path, speed);
        LOGERR("Can't open device %s @ %d", path, speed);
        return FALSE;
    }
    modbus_set_response_timeout(modbus_ctx, 0, MODBUS_RESPONSE_TIMEOUT); // response timeout
    if(modbus_connect(modbus_ctx) < 0){
        WARNX("Can't connect to device %s", path);
        LOGERR("Can't connect to device %s", path);
        motors_close_m();
        return FALSE;
    }
    DBG("Connected to %s @%d", path, speed);
    LOGDBG("Modbus connected to %s @%d", path, speed);
    io_set_ctx(modbus_ctx);
    return TRUE;
}
static int motors_open_e(const char _U_ *path, int _U_ speed){ // stub for emulation mode
    pthread_mutex_lock(&statemutex);
    for(int i = 0; i < MOTORS_AMOUNT; ++i) motstates[i].status = MOT_SLEEP;
    n_working_motors = MOTORS_AMOUNT;
    pthread_mutex_unlock(&statemutex);
    return TRUE;
}


// stop all
void motors_stop(){
    pthread_mutex_lock(&statemutex);
    flags.stop = 1;
    pthread_mutex_unlock(&statemutex);
}

// current setpoint getter
double motors_get_curntsetpoint(){
    return currentSet;
}
// set setpoint of current
int motors_set_curntsetpoint(double val){
    if(val < 0. || val > MAX_CURRENT) return FALSE;
    DBG("Change max current to %g", val);
    pthread_mutex_lock(&statemutex);
    currentSet = val;
    flags.change_current = 1;
    pthread_mutex_unlock(&statemutex);
    return TRUE;
}

// get setpoint of speed
double motors_get_speedsetpoint(){
    pthread_mutex_lock(&statemutex);
    double spd = speedSet;
    pthread_mutex_unlock(&statemutex);
    return spd;
}
// set setpoint of speed (rev/min)
sl_sock_hresult_e motors_set_speedsetpoint(double val){
    if(fabs(val) > MAX_SPEED){
        DBG("Speed to large");
        return RESULT_BADVAL;
    }
    pthread_mutex_lock(&statemutex);
    if(n_working_motors < MIN_WORKING_MOTORS){
        DBG("n_working_motors = %d", n_working_motors);
        pthread_mutex_unlock(&statemutex);
        return RESULT_FAIL;
    }
    DBG("Change speed setpoint to %g", val);
    speedSet = val;
    flags.change_speed = 1;
    pthread_mutex_unlock(&statemutex);
    return RESULT_OK;
}

// get number of active motor
int motors_get_activenum(){ return motindex; }
// set number of active motor
int motors_set_activenum(int N){
    //DBG("Set active motor=%d", N);
    if(N < 0 || N >= MOTORS_AMOUNT) return FALSE;
    motindex = N;
    return TRUE;
}

// get current value for active motor
int motors_get_actcurrent(double *val){
    if(val){
        pthread_mutex_lock(&statemutex);
        *val = motstates[motindex].current;
        pthread_mutex_unlock(&statemutex);
    }
    return TRUE;
}

// get speed for active motor
int motors_get_actspeed(double *val){
    if(val){
        pthread_mutex_lock(&statemutex);
        *val = motstates[motindex].speed;
        pthread_mutex_unlock(&statemutex);
    }
    return TRUE;
}

// get status for active motor
int motors_get_actstatus(int *val){
    if(val){
        pthread_mutex_lock(&statemutex);
        *val = motstates[motindex].status;
        pthread_mutex_unlock(&statemutex);
    }
    return TRUE;
}

// count amount of actual motors; called under locked statemutex
static void count_motors(){
    n_working_motors = 0;
    for(int i = 0; i < MOTORS_AMOUNT; ++i){
        if(motstates[i].status != MOT_OFF) ++n_working_motors;
    }
}

// should be run under locked statemutex
static void log_data(int motno){
    pthread_mutex_lock(&logmutex);
    if(!logF[motno] ||  motstates[motno].status != MOT_RUN) goto retn;
    fprintf(logF[motno], "%.3f\t%.2f\t%.2f\n",
            sl_dtime() - Tstart, motstates[motno].speed, motstates[motno].current);
retn:
    pthread_mutex_unlock(&logmutex);
}

// main motors processing routine
static void motors_process_m(){
    static int curN = 0, errctr = 0;
    static int error_cnt[MOTORS_AMOUNT] = {0};
    if(!modbus_ctx || errctr > 100){
        LOGERR("Modbus not inited or other error! Error counter = %d", errctr);
        ERRX("Modbus not inited or other error!");
    }
    pthread_mutex_lock(&statemutex);
    if(flags.all){
        if(-1 == modbus_set_slave(modbus_ctx, 0)){
            WARN("Can't set broadcast slave");
            goto reg_error;
        }
        if(flags.stop){
            DBG("User asks to stop");
            speedSet = 0.;
            // send command stop (don't check return code for broadcast messages!)
            modbus_write_register(modbus_ctx, REG_CMD, CMD_STOP);
            flags.stop = 0;
        }
        if(flags.change_current){
            DBG("User asks to change current to %g", currentSet);
            // TODO: send command "max current"?
            flags.change_current = 0;
         }
        if(flags.change_speed){
            DBG("User asks to change speed to %g", speedSet);
            if(fabs(speedSet) < SPEED_TOLERANCE){ // stop motor
                modbus_write_register(modbus_ctx, REG_CMD, CMD_STOP);
            }else{ // send command "set speed"
                uint16_t freq = REVMIN2FREQ(fabs(speedSet));
                modbus_write_register(modbus_ctx, REG_FREQ_SET, freq);
                uint16_t dir = (speedSet > 0.) ? CMD_FORWARD : CMD_REVERSE;
                //usleep(20000);
                modbus_write_register(modbus_ctx, REG_CMD, dir);
            }
            flags.change_speed = 0;
        }
    }
    // set slave N
    if(-1 == modbus_set_slave(modbus_ctx, MOTOR_ID(curN))){
        WARN("Can't set slave %d", MOTOR_ID(curN));
        goto reg_error;
    }
    //DBG("Set id %d", MOTOR_ID(curN));
    // ask for speed/status/current
    uint16_t regs[2] = {0};
    if(-1 == modbus_read_registers(modbus_ctx, REG_STATUS_MAIN, 1, regs)){
         //WARN("err in # %d (errno=%d); regs=%u,%u", curN, errno, regs[0], regs[1]);
        modbus_flush(modbus_ctx);
        if((++error_cnt[curN]) > MAX_ERRORS){ // not answer - set MOT_OFF status
            if(motstates[curN].status != MOT_OFF){
                motstates[curN].status = MOT_OFF;
                motstates[curN].speed = 0.;
                motstates[curN].current = 0.;
                LOGWARN("Motor %d disconnected!", curN);
                DBG("Motor %d not responce", curN);
            }
            error_cnt[curN] = 0;
        }
        if(++curN >= MOTORS_AMOUNT){
            curN = 0;
            count_motors();
        }
        pthread_mutex_unlock(&statemutex);
        return;
    }else{
        if(-1 == modbus_read_registers(modbus_ctx, REG_STATUS_EXT, 1, &regs[1])){
            WARN("can't read ext status of %d (errno=%d)", curN, errno);
            modbus_flush(modbus_ctx);
        }
    }
    DBG("motor %d; status: %x, extstatus: %x", curN, regs[0], regs[1]);
    error_cnt[curN] = 0;
    double rotdir = 1.;
    switch(regs[0]){
        case STATUS_CCW:
            rotdir = -1.;
            // fallthrough
        case STATUS_CW:
            DBG("status: RUN");
            motstates[curN].status = MOT_RUN;
            break;
        case STATUS_STOP:
            DBG("status: STOP");
            motstates[curN].status = MOT_SLEEP;
            break;
        default:
            DBG("status: ERROR");
            motstates[curN].status = MOT_ERROR;
    }
    if(!(regs[1] & STATUS_READY_MASK)){
        DBG("Motor not ready");
        motstates[curN].status = MOT_ERROR;
    }
    if(motstates[curN].status == MOT_ERROR){
        if(-1 == modbus_write_register(modbus_ctx, REG_CMD, CMD_RESET_FAULT)){
            WARN("Can't reset fault");
            modbus_flush(modbus_ctx);
        }
    }
    if(motstates[curN].status == MOT_RUN){ // read speed/freq only in RUN mode
        if(-1 == modbus_read_registers(modbus_ctx, REG_OUTPUT_FREQ, 1, &regs[0])){
            regs[0] = 0;
            modbus_flush(modbus_ctx);
        }
        if(-1 == modbus_read_registers(modbus_ctx, REG_OUTPUT_CURRENT, 1, &regs[1])){
            regs[1] = 0;
            modbus_flush(modbus_ctx);
        }
    }else{
        regs[0] = 0; regs[1] = 0;
    }
    motstates[curN].speed = rotdir * FREQ2REVMIN(regs[0]);
    motstates[curN].current = ((double)regs[1]) / CURRENT_SCALE;
    // Logging
    log_data(curN);
    if(++curN >= MOTORS_AMOUNT){
        curN = 0;
        count_motors();
    }
    errctr = 0;
    pthread_mutex_unlock(&statemutex);
    return;
reg_error:
    modbus_flush(modbus_ctx);
    pthread_mutex_unlock(&statemutex);
    ++errctr;
}

static void motors_process_e(){
    static double t0 = -1., curspeed = 0.;
    double curt = sl_dtime();
    if(t0 < 0.) t0 = curt;
    double dt = curt - t0, curcurrent = 0.;
    pthread_mutex_lock(&statemutex);
    int curstatus = motstates[0].status;
    if(flags.all){
        if(flags.stop){
            speedSet = 0.;
            if(curstatus != MOT_RUN) curstatus = MOT_SLEEP;
        }
        flags.all = 0;
    }
    // both curspeed and speedSet are signed
    if(fabs(curspeed - speedSet) > SPEED_TOLERANCE){ // need to calculate new speed value
        double acceleration = (curspeed < speedSet) ? EMUL_ACCEL : -EMUL_ACCEL;
        double newspeed = curspeed + acceleration * dt / 60.; // acceleration in min^{-2}
        if(acceleration > 0.){
            if(newspeed > speedSet) newspeed = speedSet;
        }else{
            if(newspeed < speedSet) newspeed = speedSet;
        }
        curspeed = newspeed;
        curcurrent = currentSet;
        curstatus = MOT_RUN;
        DBG("Now speed = %g", curspeed);
    }else{
        if(fabs(curspeed) < SPEED_TOLERANCE) curstatus = MOT_SLEEP; // stopped
        else curcurrent = currentSet * 0.6;
    }
    t0 = curt;
    for(int i = 0; i < MOTORS_AMOUNT; ++i){
        motstates[i].status = curstatus;
        motstates[i].current = curcurrent;
        motstates[i].speed = curspeed;
        log_data(i);
    }
    pthread_mutex_unlock(&statemutex);
}

int (*motors_open)(const char *, int) = motors_open_m;
void (*motors_close)() = motors_close_m;
void (*motors_process)() = motors_process_m;

// Run only @ start of main()
void set_emulation_mode(){
    LOGMSG("Set emulation mode");
    pthread_mutex_lock(&statemutex);
    motors_open =  motors_open_e;
    motors_close = motors_close_e;
    motors_process = motors_process_e;
    pthread_mutex_unlock(&statemutex);
}

int motors_get_working_amount(){ return n_working_motors; }

void get_logfile_prefix(char buf[MAX_LOGPREFIX_LEN+1]){ strcpy(buf, logprefix); }

int set_logfile_prefix(char *value){
    if(strlen(value) > MAX_LOGPREFIX_LEN) return FALSE;
    char *ptr = value;
    while(*ptr){
        char c = *ptr;
        if(c == '/' || c == '%' || c <= ' ' || c > 126) return FALSE;
        ++ptr;
    }
    strcpy(logprefix, value);
    return TRUE;
}

int start_log(){
    char buf[PATH_MAX+1];
    pthread_mutex_lock(&logmutex);
    int errctr = 0;
    for(int i = 0; i < MOTORS_AMOUNT; ++i){
        if(logF[i]) fclose(logF[i]);
        snprintf(buf, PATH_MAX, "%s/%s_%02d.log", G.motlogdir, logprefix, i);
        logF[i] = fopen(buf, "w");
        if(!logF[i]) ++errctr;
    }
    pthread_mutex_unlock(&logmutex);
    if(errctr == MOTORS_AMOUNT) return FALSE;
    Tstart = sl_dtime();
    return TRUE;
}

void stop_log(){
    pthread_mutex_lock(&logmutex);
    for(int i = 0; i < MOTORS_AMOUNT; ++i){
        if(logF[i]){
            fclose(logF[i]);
            logF[i] = NULL;
        }
    }
    pthread_mutex_unlock(&logmutex);
}
