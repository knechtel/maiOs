/* Relógio: RTC, hora local e data por extenso. */
#include "console.h"
#include "io.h"
#include "scheduler.h"
#include "system.h"

/* The RTC is UTC; show local time for Sao Paulo without changing system time. */
#define LOCAL_UTC_OFFSET_HOURS (-3)

static uint8_t rtc_read_register(uint8_t reg)
{
    outb(0x70, reg);
    return inb(0x71);
}

static void print_two_digits(uint8_t value)
{
    put_char((char)('0' + value / 10));
    put_char((char)('0' + value % 10));
}

typedef struct {
    unsigned int year;
    uint8_t month, day, hour, minute, second;
} local_date_time_t;

static int read_local_date_time(local_date_time_t *time)
{
    uint8_t second, minute, hour, day, month, year, century, status;
    unsigned int attempt;
    for (attempt = 0; attempt < 100000; ++attempt) {
        if (rtc_read_register(0x0A) & 0x80) continue;
        second = rtc_read_register(0x00);
        minute = rtc_read_register(0x02);
        hour = rtc_read_register(0x04);
        day = rtc_read_register(0x07);
        month = rtc_read_register(0x08);
        year = rtc_read_register(0x09);
        century = rtc_read_register(0x32);
        status = rtc_read_register(0x0B);
        if (!(rtc_read_register(0x0A) & 0x80) && second == rtc_read_register(0x00)) break;
    }
    if (attempt == 100000) return -1;
    uint8_t pm = (hour & 0x80) != 0;
    hour &= 0x7f;
    if (!(status & 0x04)) {
        second = (uint8_t)((second & 0x0f) + (second >> 4) * 10);
        minute = (uint8_t)((minute & 0x0f) + (minute >> 4) * 10);
        hour = (uint8_t)((hour & 0x0f) + (hour >> 4) * 10);
        day = (uint8_t)((day & 0x0f) + (day >> 4) * 10);
        month = (uint8_t)((month & 0x0f) + (month >> 4) * 10);
        year = (uint8_t)((year & 0x0f) + (year >> 4) * 10);
        century = (uint8_t)((century & 0x0f) + (century >> 4) * 10);
    }
    if (!(status & 0x02)) {
        hour %= 12;
        if (pm) hour += 12;
    }
    unsigned int full_year = century >= 19 && century <= 99
        ? (unsigned int)century * 100u + year
        : (year >= 70 ? 1900u + year : 2000u + year);
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 ||
        minute > 59 || second > 60) return -2;
    int local_hour = (int)hour + LOCAL_UTC_OFFSET_HOURS;
    if (local_hour < 0) {
        local_hour += 24;
        if (--day == 0) {
            if (--month == 0) { month = 12; --full_year; }
            static const uint8_t days_in_month[] = {31,28,31,30,31,30,31,31,30,31,30,31};
            day = days_in_month[month - 1];
            if (month == 2 && (full_year % 4 == 0) &&
                (full_year % 100 != 0 || full_year % 400 == 0)) ++day;
        }
    } else if (local_hour >= 24) {
        local_hour -= 24;
        static const uint8_t days_in_month[] = {31,28,31,30,31,30,31,31,30,31,30,31};
        unsigned int limit = days_in_month[month - 1];
        if (month == 2 && (full_year % 4 == 0) &&
            (full_year % 100 != 0 || full_year % 400 == 0)) ++limit;
        if (++day > limit) { day = 1; if (++month > 12) { month = 1; ++full_year; } }
    }
    *time = (local_date_time_t){full_year, month, day, (uint8_t)local_hour, minute, second};
    return 0;
}

static int64_t realtime_offset_seconds;

void initialize_realtime(void)
{
    local_date_time_t time;
    if (read_local_date_time(&time) || time.year < 1970) return;
    static const uint16_t days_before_month[] = {0,31,59,90,120,151,181,212,243,273,304,334};
    int64_t days = days_before_month[time.month - 1] + time.day - 1;
    for (unsigned int year = 1970; year < time.year; ++year)
        days += 365 + (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
    if (time.month > 2 && time.year % 4 == 0 &&
        (time.year % 100 != 0 || time.year % 400 == 0)) ++days;
    realtime_offset_seconds = days * 86400 +
        ((int)time.hour - LOCAL_UTC_OFFSET_HOURS) * 3600 +
        time.minute * 60 + time.second - (int64_t)(scheduler_ticks() / 100u);
}

int64_t maios_realtime_offset(void)
{
    return realtime_offset_seconds;
}

void show_date_time(void)
{
    local_date_time_t time;
    int error = read_local_date_time(&time);
    if (error) {
        print(error == -1 ? "Relogio RTC indisponivel.\n" : "Data do relogio RTC invalida.\n");
        return;
    }
    print_two_digits(time.day); put_char('/');
    print_two_digits(time.month); put_char('/');
    put_char((char)('0' + (time.year / 1000) % 10));
    put_char((char)('0' + (time.year / 100) % 10));
    put_char((char)('0' + (time.year / 10) % 10));
    put_char((char)('0' + time.year % 10));
    put_char(' ');
    print_two_digits(time.hour); put_char(':');
    print_two_digits(time.minute); put_char(':');
    print_two_digits(time.second); put_char('\n');
}

void login_clock(char clock[40], int twelve_hours)
{
    static const char *const months[] = {
        "jan", "fev", "mar", "abr", "mai", "jun", "jul", "ago", "set", "out", "nov", "dez"
    };
    local_date_time_t time;
    if (read_local_date_time(&time)) {
        clock[0] = 0;
        return;
    }
    static const char *const weekdays[] = {"Dom", "Seg", "Ter", "Qua", "Qui", "Sex", "Sab"};
    static const int weekday_offsets[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    unsigned int year = time.year - (time.month < 3);
    unsigned int weekday = (year + year / 4 - year / 100 + year / 400 +
                            weekday_offsets[time.month - 1] + time.day) % 7;
    const char *day = weekdays[weekday], *month = months[time.month - 1];
    unsigned int hour = time.hour;
    if (twelve_hours) hour = hour % 12 ? hour % 12 : 12;
    char value[] = {
        day[0], day[1], day[2], ',', ' ',
        (char)('0' + time.day / 10), (char)('0' + time.day % 10),
        ' ', 'd', 'e', ' ', month[0], month[1], month[2], ' ', ' ', ' ',
        (char)('0' + hour / 10), (char)('0' + hour % 10), ':',
        (char)('0' + time.minute / 10), (char)('0' + time.minute % 10),
        twelve_hours ? ' ' : 0, time.hour < 12 ? 'A' : 'P', 'M', 0
    };
    for (size_t i = 0; i < sizeof(value); ++i) clock[i] = value[i];
}
