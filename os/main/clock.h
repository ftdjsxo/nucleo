/*
 * Nucleo - orologio di sistema
 *
 * L'ora di sistema (time(), localtime_r) con il fuso di Roma, ora legale compresa. Il contatore RTC
 * continua nei riavvii a caldo (cambio di profilo); a freddo, senza batteria, si riparte dall'ultima
 * ora salvata in NVS o, se manca, dalla data della compilazione alle 09:41.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

void clock_init(void);
/* l'ora locale adesso */
void clock_now(struct tm *out);
/* imposta l'ora locale (secondi a zero) e la salva */
void clock_set_local(int year, int month, int day, int hour, int minute);
/* da chiamare ogni tanto (ogni frame va bene): ogni 10 minuti salva l'ora in NVS, fuori dal frame */
void clock_tick(void);
/* per il cambio di profilo: i microsecondi dell'epoca, e il ripristino dopo il riavvio */
int64_t clock_epoch_us(void);
void clock_restore(int64_t epoch_us);
