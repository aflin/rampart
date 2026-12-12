/*
    rp_tz.c
    copyright (c) 2026 Aaron Flin
    LICENSE: MIT

    to compile as a command line utility:
    gcc -DTEST -o rp_tz rp_tz.c
*/

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <dirent.h>
#include <limits.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include "rp_tz.h"

#define rp_tz_zone_setlink(_zone) do{ _zone->flags=1; } while (0)


rp_tz_zone_entry *rp_tz_get_entry(rp_tz_zone *z, char **name)
{
    if(rp_tz_zone_islink(z))
    {
        rp_tz_zone_link *link = (rp_tz_zone_link *)z;
        if(name)
            *name = link->timezone_name; //set name to link name, not entry name;
        return link->entry;          //return entry
    }

    if(name)
        *name = z->timezone_name;
    return (rp_tz_zone_entry *)z;
}

static rp_tz_zone *free_tz_zone(rp_tz_zone *zone) {
    if(!zone)
        return zone;

    if(zone->timezone_name)
        free(zone->timezone_name);

    if(!rp_tz_zone_islink(zone))
    {
        rp_tz_zone_entry *ezone = rp_tz_get_entry(zone,NULL);

        if(ezone->transitions)
            free(ezone->transitions);
        if(ezone->types)
            free(ezone->types);
        if(ezone->ttinfo)
            free(ezone->ttinfo);
        if(ezone->abbrs)
            free(ezone->abbrs);
        if(ezone->filename)
            free(ezone->filename);
    }
    free(zone);
    return NULL;
}

// bug fix: cast to uint32_t before shifting to avoid undefined behavior - 2026-02-27
static inline int32_t read_int32_from_chars(const unsigned char *chars) {
    return ((uint32_t)chars[0] << 24) | ((uint32_t)chars[1] << 16) | ((uint32_t)chars[2] << 8) | (uint32_t)chars[3];
}


static int32_t read_int32(FILE *file) {
    unsigned char buf[4];
    if (fread(buf, 1, 4, file) != 4) {
        perror("Error reading file");
        exit(EXIT_FAILURE);
    }
    return ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) | ((uint32_t)buf[2] << 8) | (uint32_t)buf[3];
}

/* ---- slim TZif files: the footer rule ----------------------------------
   A slim file lists transitions only until the zone's rules become regular;
   after that the POSIX TZ string in its footer (RFC 8536 section 3.3,
   e.g. "PST8PDT,M3.2.0,M11.1.0") gives them.  A fat file lists them through
   2037, so to read a slim file the same way, the footer's transitions are
   generated up to then. */

#define RP_TZ_LAST_YEAR 2037

/* days from 1970-01-01 to y-m-d (proleptic Gregorian; Hinnant's algorithm) */
static int64_t rp_tz_days_from_civil(int64_t y, unsigned m, unsigned d)
{
    int64_t era;
    unsigned yoe, doy, doe;

    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static int rp_tz_is_leap(int64_t y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

static int64_t rp_tz_year_of(int64_t t)
{
    int64_t y = 1970 + t / 31556952;          /* close; fix up below */
    while (rp_tz_days_from_civil(y, 1, 1) * 86400 > t) y--;
    while (rp_tz_days_from_civil(y + 1, 1, 1) * 86400 <= t) y++;
    return y;
}

/* abbreviation: letters, or <...> holding letters, digits, + and - */
static const char *rp_tz_parse_name(const char *s, char *out, size_t outsz)
{
    size_t n = 0;
    if (*s == '<') {
        s++;
        while (*s && *s != '>') { if (n + 1 < outsz) out[n++] = *s; s++; }
        if (*s != '>') return NULL;
        s++;
    } else {
        while ((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z')) { if (n + 1 < outsz) out[n++] = *s; s++; }
    }
    out[n] = '\0';
    return n >= 3 ? s : NULL;
}

/* [+-]hh[:mm[:ss]], hours up to 167 (RFC 8536); seconds into *v */
static const char *rp_tz_parse_hms(const char *s, int32_t *v)
{
    int sign = 1, h = 0, m = 0, sec = 0;
    if (*s == '+' || *s == '-') { if (*s == '-') sign = -1; s++; }
    if (*s < '0' || *s > '9') return NULL;
    while (*s >= '0' && *s <= '9') h = h * 10 + (*s++ - '0');
    if (*s == ':') { s++; while (*s >= '0' && *s <= '9') m = m * 10 + (*s++ - '0');
        if (*s == ':') { s++; while (*s >= '0' && *s <= '9') sec = sec * 10 + (*s++ - '0'); } }
    if (h > 167 || m > 59 || sec > 59) return NULL;
    *v = sign * (h * 3600 + m * 60 + sec);
    return s;
}

typedef struct { int kind; int m, w, d; int32_t secs; } rp_tz_rule;   /* kind: 'J', 'n', 'M' */

static const char *rp_tz_parse_rule(const char *s, rp_tz_rule *r)
{
    r->secs = 7200;                           /* 02:00:00 by default */
    if (*s == 'M') {
        r->kind = 'M';
        if (sscanf(s + 1, "%d.%d.%d", &r->m, &r->w, &r->d) != 3 ||
            r->m < 1 || r->m > 12 || r->w < 1 || r->w > 5 || r->d < 0 || r->d > 6) return NULL;
        s++;
        while (*s && *s != '/' && *s != ',') s++;
    } else {
        r->kind = *s == 'J' ? 'J' : 'n';
        if (*s == 'J') s++;
        if (*s < '0' || *s > '9') return NULL;
        r->d = 0;
        while (*s >= '0' && *s <= '9') r->d = r->d * 10 + (*s++ - '0');
    }
    if (*s == '/') { s = rp_tz_parse_hms(s + 1, &r->secs); if (!s) return NULL; }
    return s;
}

/* seconds from 1970 of the rule's day in year y, at 00:00 local */
static int64_t rp_tz_rule_day(const rp_tz_rule *r, int64_t y)
{
    int64_t day;
    if (r->kind == 'J')                        /* 1..365, Feb 29 never counted */
        day = rp_tz_days_from_civil(y, 1, 1) + r->d - 1 + (rp_tz_is_leap(y) && r->d >= 60);
    else if (r->kind == 'n')                   /* 0..365 */
        day = rp_tz_days_from_civil(y, 1, 1) + r->d;
    else {
        static const int mdays[] = {31,28,31,30,31,30,31,31,30,31,30,31};
        int64_t first = rp_tz_days_from_civil(y, (unsigned)r->m, 1);
        int wd = (int)(((first % 7) + 7 + 4) % 7);   /* 1970-01-01 was a Thursday */
        int dim = mdays[r->m - 1] + (r->m == 2 && rp_tz_is_leap(y));
        int dom = 1 + (r->d - wd + 7) % 7 + (r->w - 1) * 7;
        while (dom > dim) dom -= 7;
        day = first + dom - 1;
    }
    return day * 86400;
}

/* index of the ttinfo entry with this offset, DST flag and abbreviation,
   adding one (and the abbreviation) if there is none; -1 if out of room */
static int rp_tz_find_type(rp_tz_zone_entry *z, int32_t off, int isdst, const char *abbr)
{
    size_t alen = strlen(abbr) + 1;
    int i, ai = -1;

    for (i = 0; i < z->typecnt; i++)
        if (z->ttinfo[i].gmtoff == off && !!z->ttinfo[i].isdst == !!isdst &&
            z->ttinfo[i].abbrind < z->charcnt && !strcmp(z->abbrs + z->ttinfo[i].abbrind, abbr))
            return i;
    if (z->typecnt >= TZ_MAX_TYPES) return -1;
    for (i = 0; i + (int)alen <= z->charcnt; i++)
        if (!memcmp(z->abbrs + i, abbr, alen)) { ai = i; break; }
    if (ai < 0) {
        if (z->charcnt + (int)alen > TZ_MAX_CHARS || z->charcnt + (int)alen > 255) return -1;
        TZ_REMALLOC(z->abbrs, (size_t)z->charcnt + alen);
        memcpy(z->abbrs + z->charcnt, abbr, alen);
        ai = z->charcnt;
        z->charcnt += (int32_t)alen;
    }
    TZ_REMALLOC(z->ttinfo, ((size_t)z->typecnt + 1) * sizeof(rp_tz_type));
    z->ttinfo[z->typecnt].gmtoff = off;
    z->ttinfo[z->typecnt].isdst = (unsigned char)!!isdst;
    z->ttinfo[z->typecnt].abbrind = (unsigned char)ai;
    return z->typecnt++;
}

static void rp_tz_add_transition(rp_tz_zone_entry *z, int64_t t, int type)
{
    if (z->timecnt >= TZ_MAX_TIMES || t > INT32_MAX) return;
    if (z->timecnt && t <= z->transitions[z->timecnt - 1]) return;
    TZ_REMALLOC(z->transitions, ((size_t)z->timecnt + 1) * sizeof(int32_t));
    TZ_REMALLOC(z->types,       ((size_t)z->timecnt + 1) * sizeof(unsigned char));
    z->transitions[z->timecnt] = (int32_t)t;
    z->types[z->timecnt] = (unsigned char)type;
    z->timecnt++;
}

/* add the transitions the footer's TZ string gives, after the last listed
   one, through RP_TZ_LAST_YEAR; a string that cannot be read adds none */
static void rp_tz_expand_footer(rp_tz_zone_entry *z, const char *tzs)
{
    char stdname[64], dstname[64];
    int32_t stdoff, dstoff;
    rp_tz_rule start, end;
    const char *s = tzs;
    int stdtype, dsttype;
    int64_t y, y0;

    if (!(s = rp_tz_parse_name(s, stdname, sizeof(stdname))) || !(s = rp_tz_parse_hms(s, &stdoff)))
        return;
    stdoff = -stdoff;                          /* POSIX: west of Greenwich is positive */
    if (!*s)                                   /* no DST: the last type already holds */
        return;
    if (!(s = rp_tz_parse_name(s, dstname, sizeof(dstname)))) return;
    dstoff = stdoff + 3600;
    if (*s && *s != ',') {
        if (!(s = rp_tz_parse_hms(s, &dstoff))) return;
        dstoff = -dstoff;
    }
    if (*s != ',') return;                     /* no rule: none in the footer to expand */
    if (!(s = rp_tz_parse_rule(s + 1, &start)) || *s != ',' ||
        !(s = rp_tz_parse_rule(s + 1, &end)) || *s)
        return;
    if ((stdtype = rp_tz_find_type(z, stdoff, 0, stdname)) < 0 ||
        (dsttype = rp_tz_find_type(z, dstoff, 1, dstname)) < 0)
        return;

    y0 = z->timecnt ? rp_tz_year_of(z->transitions[z->timecnt - 1]) : 1970;
    for (y = y0; y <= RP_TZ_LAST_YEAR; y++) {
        /* the start is given in standard time, the end in daylight time */
        int64_t ts = rp_tz_rule_day(&start, y) + start.secs - stdoff;
        int64_t te = rp_tz_rule_day(&end, y) + end.secs - dstoff;
        if (ts < te) { rp_tz_add_transition(z, ts, dsttype); rp_tz_add_transition(z, te, stdtype); }
        else         { rp_tz_add_transition(z, te, stdtype); rp_tz_add_transition(z, ts, dsttype); }
    }
}

static int rp_tz_read_bytes(FILE *f, void *buf, size_t n)
{
    return fread(buf, 1, n, f) == n;
}

static int32_t rp_tz_get32(const unsigned char *b)
{
    return (int32_t)(((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3]);
}

/* read the version 2+ data of a slim file (positioned at its header) into
   zone, then expand its footer; 0 on a malformed file */
static int rp_tz_read_v2(FILE *file, rp_tz_zone_entry *zone)
{
    rp_tz_header h;
    int32_t leapcnt, isstdcnt, isutcnt;
    unsigned char b[8];
    char footer[256];
    int i, c;
    size_t n;

    if (!rp_tz_read_bytes(file, &h, sizeof(h)) || strncmp(h.magic, TZ_MAGIC, 4) != 0)
        return 0;
    zone->timecnt = read_int32_from_chars(h.tzh_timecnt);
    zone->typecnt = read_int32_from_chars(h.tzh_typecnt);
    zone->charcnt = read_int32_from_chars(h.tzh_charcnt);
    leapcnt = read_int32_from_chars(h.tzh_leapcnt);
    isstdcnt = read_int32_from_chars(h.tzh_ttisstdcnt);
    isutcnt = read_int32_from_chars(h.tzh_ttisgmtcnt);
    if (zone->typecnt < 1 || zone->typecnt > TZ_MAX_TYPES ||
        zone->timecnt < 0 || zone->timecnt > TZ_MAX_TIMES ||
        zone->charcnt < 0 || zone->charcnt > TZ_MAX_CHARS ||
        leapcnt < 0 || isstdcnt < 0 || isutcnt < 0)
        return 0;

    TZ_REMALLOC(zone->transitions, ((size_t)zone->timecnt + 1) * sizeof(int32_t));
    TZ_REMALLOC(zone->types,       ((size_t)zone->timecnt + 1) * sizeof(unsigned char));
    TZ_REMALLOC(zone->ttinfo,      (size_t)zone->typecnt * sizeof(rp_tz_type));
    TZ_REMALLOC(zone->abbrs,       (size_t)zone->charcnt + 1);

    /* 64-bit times, kept in the 32-bit field as version 1 data is (clamped:
       some files start with a "big bang" sentinel) */
    for (i = 0; i < zone->timecnt; i++) {
        int64_t t;
        if (!rp_tz_read_bytes(file, b, 8)) return 0;
        /* (shifted as unsigned: a left shift of a negative value is undefined) */
        t = (int64_t)(((uint64_t)(uint32_t)rp_tz_get32(b) << 32) | (uint32_t)rp_tz_get32(b + 4));
        zone->transitions[i] = t < INT32_MIN ? INT32_MIN : t > INT32_MAX ? INT32_MAX : (int32_t)t;
    }
    if (zone->timecnt && !rp_tz_read_bytes(file, zone->types, (size_t)zone->timecnt)) return 0;
    for (i = 0; i < zone->typecnt; i++) {
        if (!rp_tz_read_bytes(file, b, 6)) return 0;
        zone->ttinfo[i].gmtoff = rp_tz_get32(b);
        zone->ttinfo[i].isdst = b[4];
        zone->ttinfo[i].abbrind = b[5];
    }
    if (zone->charcnt && !rp_tz_read_bytes(file, zone->abbrs, (size_t)zone->charcnt)) return 0;

    /* skip leap seconds (12 bytes each in version 2) and the std/ut flags */
    if (fseek(file, (long)leapcnt * 12 + isstdcnt + isutcnt, SEEK_CUR) != 0) return 1;
    /* the footer: "\n<TZ string>\n" */
    if ((c = fgetc(file)) != '\n') return 1;
    for (n = 0; (c = fgetc(file)) != EOF && c != '\n' && n + 1 < sizeof(footer); n++)
        footer[n] = (char)c;
    footer[n] = '\0';
    if (c == '\n' && n)
        rp_tz_expand_footer(zone, footer);
    return 1;
}

static rp_tz_zone * extract_timezone_info(char *path, int base_path_len) {
    rp_tz_header header;
    FILE *file;

    file = fopen(path, "rb");

    if (file == NULL) {
        return NULL;
    }

    rp_tz_zone_entry *zone=NULL;

    TZ_CALLOC(zone,sizeof(rp_tz_zone_entry));

    zone->timezone_name=strdup(path+base_path_len);
    zone->filename = realpath(path,NULL); //malloc

    fread(&header, 1, sizeof(header), file);

    if (strncmp(header.magic, TZ_MAGIC, 4) != 0)
    {
#ifdef WARN
        fprintf(stderr, "could not load file %s - bad magic\n", path);
#endif
        goto error;
    }

    zone->timecnt = read_int32_from_chars(header.tzh_timecnt);
    zone->typecnt = read_int32_from_chars(header.tzh_typecnt);
    zone->charcnt = read_int32_from_chars(header.tzh_charcnt);

    /* A "slim" file (zic -b slim, the default since tz 2020b; e.g. the PyPI
       tzdata package that the Windows build ships) leaves the version 1
       (32-bit) section empty and has everything in the version 2+ (64-bit)
       section after it.  Read that one instead -- only then, so fat files
       read exactly as before. */
    if (header.version >= '2' && zone->timecnt == 0 && zone->typecnt <= 1)
    {
        int32_t leapcnt = read_int32_from_chars(header.tzh_leapcnt),
                isstdcnt = read_int32_from_chars(header.tzh_ttisstdcnt),
                isutcnt = read_int32_from_chars(header.tzh_ttisgmtcnt);
        long skip = (long)zone->timecnt * 5 + (long)zone->typecnt * 6 + zone->charcnt +
                    (long)leapcnt * 8 + isstdcnt + isutcnt;

        if (leapcnt < 0 || isstdcnt < 0 || isutcnt < 0 ||
            fseek(file, skip, SEEK_CUR) != 0 ||
            !rp_tz_read_v2(file, zone))
            goto error;
        fclose(file);
        return (rp_tz_zone *)zone;
    }

    if(
        zone->typecnt < 0 || zone->typecnt > TZ_MAX_TYPES ||
        zone->timecnt < 0 || zone->timecnt > TZ_MAX_TIMES ||
        zone->charcnt < 0 || zone->charcnt > TZ_MAX_CHARS
    )
    {
#ifdef WARN
        fprintf(stderr, "could not load file %s - count over limit\n", path);
#endif
        goto error;
    }


    TZ_REMALLOC(zone->transitions, zone->timecnt * sizeof(int32_t));
    TZ_REMALLOC(zone->types,       zone->timecnt * sizeof(unsigned char));
    TZ_REMALLOC(zone->ttinfo,      zone->typecnt * sizeof(rp_tz_type));
    TZ_REMALLOC(zone->abbrs,       zone->charcnt * sizeof(char));

    for (int i = 0; i < zone->timecnt; i++) {
        zone->transitions[i] = read_int32(file);
    }

    fread(zone->types, 1, zone->timecnt, file);

    for (int i = 0; i < zone->typecnt; i++) {
        zone->ttinfo[i].gmtoff = read_int32(file);
        fread(&zone->ttinfo[i].isdst, 1, 1, file);
        fread(&zone->ttinfo[i].abbrind, 1, 1, file);
    }

    fread(zone->abbrs, 1, zone->charcnt, file);

    fclose(file);

    return (rp_tz_zone *)zone;

    error:
    if(zone)
        free_tz_zone((rp_tz_zone*)zone);
    fclose(file);
    return NULL;
}


static inline void insert_abbr(rp_timezones *tz, char *abbr, int32_t off, rp_tz_zone *zone, int abbr_idx)
{
    int i=0;
    rp_tz_abbr *abbr_s=NULL, *cur;

    for(;i<tz->nabbreviations;i++)
    {
        cur=tz->abbreviations[i];
        if(!strcmp(cur->abbr,abbr))
        {
            abbr_s=cur;
            break;
        }
    }

    if(!abbr_s)
    {
        TZ_REMALLOC(tz->abbreviations, (1 + tz->nabbreviations) * sizeof(rp_tz_abbr *));
        TZ_CALLOC(tz->abbreviations[tz->nabbreviations], sizeof(rp_tz_abbr));
        abbr_s = tz->abbreviations[tz->nabbreviations];
        abbr_s->abbr=abbr;
        tz->nabbreviations++;
    }

    TZ_REMALLOC(abbr_s->gmtoffs,    (1+abbr_s->nentries) * sizeof(uint32_t));
    TZ_REMALLOC(abbr_s->tz_zones,   (1+abbr_s->nentries) * sizeof(rp_tz_zone *));
    TZ_REMALLOC(abbr_s->tz_indexes, (1+abbr_s->nentries) * sizeof(unsigned char));
    abbr_s->gmtoffs[abbr_s->nentries]=off;
    abbr_s->tz_zones[abbr_s->nentries]=zone;
    abbr_s->tz_indexes[abbr_s->nentries]=(unsigned char)abbr_idx;
    abbr_s->nentries++;
}

static inline void insert_abbrs(rp_timezones *tz, int idx)
{
    int i=0;

    rp_tz_zone_entry *zone = rp_tz_get_entry(tz->zones[idx],NULL);

    for (i = 0; i < zone->typecnt; i++) {
        char *abbr=&zone->abbrs[zone->ttinfo[i].abbrind];
        insert_abbr(tz, abbr, zone->ttinfo[i].gmtoff, tz->zones[idx], i);
    }
}

static int cmp_abbr(const void *a, const void *b)
{
    return strcmp( (*(rp_tz_abbr **)a)->abbr, (*(rp_tz_abbr **)b)->abbr);
}

static void make_abbreviations(rp_timezones *tz)
{
    int i=0, j=0;
    int32_t lastoff=-1;

    for(i=0; i<tz->nzones; i++)
        insert_abbrs(tz, i);

    for(i=0; i<tz->nabbreviations; i++)
    {
        rp_tz_abbr *abbr_s = tz->abbreviations[i];

        lastoff=-INT32_MAX;
        for(j=0;j<abbr_s->nentries;j++)
        {
            if(lastoff != -INT32_MAX && lastoff != abbr_s->gmtoffs[j])
            {
                abbr_s->ambiguous=1;
                break;
            }
            lastoff=abbr_s->gmtoffs[j];
        }
    }
    qsort(tz->abbreviations, tz->nabbreviations, sizeof(rp_tz_abbr*), cmp_abbr);
}

static rp_timezones * _proc_links(rp_timezones *tz, const char *path, int base_path_len)
{
    struct dirent *entry;
    DIR *dp = opendir(path);
    char fullpath[PATH_MAX];

    if (dp == NULL) {
        return tz;
    }

    while ((entry = readdir(dp)))
    {
        snprintf(fullpath, sizeof(fullpath), "%s/%s", path, entry->d_name);

        if (entry->d_type == DT_DIR)
        {
            if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
            {
                tz=_proc_links(tz, fullpath, base_path_len);
            }
        }
        else if (entry->d_type == DT_LNK)
        {
            char rpath[PATH_MAX];
            rp_tz_zone_link *link=NULL;
            rp_tz_zone *entry=NULL;
            int i=0;

            // bug fix: added realpath() NULL check with continue - 2026-02-27
            if(!realpath(fullpath, rpath))
                continue;

            for(;i<tz->nzones;i++)
            {
                if(!rp_tz_zone_islink(tz->zones[i]) && !strcmp( ((rp_tz_zone_entry *)tz->zones[i])->filename, rpath))
                {
                    entry=tz->zones[i];
                    break;
                }
            }

            if(entry)
            {

                TZ_REMALLOC(link, sizeof(rp_tz_zone_link));
                rp_tz_zone_setlink(link);
                link->timezone_name=strdup(fullpath+base_path_len);
                link->entry=(rp_tz_zone_entry*)entry;

                TZ_REMALLOC(tz->zones, (tz->nzones+1) * sizeof(rp_tz_zone *));
                tz->zones[tz->nzones]=(rp_tz_zone*)link;
                tz->nzones++;
            }
        }
    }
    closedir(dp);
    return tz;
}

static rp_timezones * _extract_all(rp_timezones *tz, const char *path, int base_path_len)
{
    struct dirent *entry;
    DIR *dp = opendir(path);
    char fullpath[PATH_MAX];

    if (dp == NULL) {
        return tz;
    }

    while ((entry = readdir(dp)))
    {
        snprintf(fullpath, sizeof(fullpath), "%s/%s", path, entry->d_name);
        if (entry->d_type == DT_DIR)
        {
            if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
            {
                tz=_extract_all(tz, fullpath, base_path_len);
            }
        }
        else if (entry->d_type == DT_REG)
        {
            rp_tz_zone *entry = extract_timezone_info(fullpath, base_path_len);
            if(entry)
            {
                TZ_REMALLOC(tz->zones, (tz->nzones+1) * sizeof(rp_tz_zone *));
                tz->zones[tz->nzones]=entry;
                tz->nzones++;
            }
        }
    }
    closedir(dp);
    return tz;

}

static int cmp_tz(const void *a, const void *b)
{
    return strcmp( (*(rp_tz_zone **)a)->timezone_name, (*(rp_tz_zone **)b)->timezone_name);
}

#ifdef _WIN32
/* Windows has no /usr/share/zoneinfo: $TZDIR, else the copy beside rampart
   (<rampart dir>/share/zoneinfo -- cmake/windows/tzdata.cmake puts it there) */
extern char rampart_dir[PATH_MAX];

static char *rp_tz_default_path(void)
{
    static char p[PATH_MAX];
    const char *e = getenv("TZDIR");

    if(e && *e)
        return (char *)e;
    snprintf(p, sizeof(p), "%s/share/zoneinfo", rampart_dir);
    return p;
}
#endif

rp_timezones *rp_tz_load_timezones(char *path)
{
    rp_timezones *ret = NULL;

    if(!path)
#ifdef _WIN32
        path=rp_tz_default_path();
#else
        path=RP_TIMEZONE_PATH;
#endif

    TZ_CALLOC(ret, sizeof(rp_timezones));

    ret = _extract_all(ret, path, strlen(path)+1);
    ret = _proc_links(ret, path, strlen(path)+1);
    make_abbreviations(ret);
    qsort(ret->zones, ret->nzones, sizeof(rp_tz_zone*), cmp_tz);
    return ret;
}

static void free_abbr(rp_tz_abbr *a)
{
    if(!a)
        return;

    //abbr and tzzones[x] (but not tzzones) are freed in free_tz_zone
    if(a->gmtoffs)
        free(a->gmtoffs);

    if(a->tz_zones)
        free(a->tz_zones);

    if(a->tz_indexes)
        free(a->tz_indexes);

    free(a);
}

rp_timezones *rp_tz_timezones_free(rp_timezones *tz)
{
    int i=0;
    if(!tz)
        return tz;
    for(i=0; i<tz->nzones; i++)
        free_tz_zone(tz->zones[i]);

    free(tz->zones);

    for(i=0;i<tz->nabbreviations;i++)
        free_abbr(tz->abbreviations[i]);

    free(tz->abbreviations);

    free(tz);
    return NULL;
}

rp_tz_abbr *rp_tz_find_abbr(rp_timezones *tz, char *abbr)
{
    rp_tz_abbr search, **res, *searchp=&search;

    search.abbr=abbr;
    res=bsearch(&searchp, tz->abbreviations, tz->nabbreviations, sizeof(rp_tz_abbr*), cmp_abbr);

    if(!res)
        return NULL;
    return *res;
}

#define MAX_ABBR_LEN 5
#define MIN_ABBR_LEN 3

rp_tz_abbr *rp_tz_find_abbr_match(rp_timezones *tz, char *abbr, char **matched)
{
    rp_tz_abbr search, **res=NULL, *searchp=&search;
    char *s = strndup(abbr, MAX_ABBR_LEN);
    int i=strlen(s);

    search.abbr=s;
    for (; i>=MIN_ABBR_LEN && !res; i--)
    {
        s[i]='\0';
        //printf("searching for '%s'\n", search.abbr);
        res=bsearch(&searchp, tz->abbreviations, tz->nabbreviations, sizeof(rp_tz_abbr*), cmp_abbr);
    }

    if(!res)
    {
        free(s);
        if(matched)
            *matched=NULL;
        return NULL;
    }

    if(matched)
        *matched=s;
    else
        free(s);

    return *res;
}


rp_tz_zone *rp_tz_find_zone(rp_timezones *tz, char *tzname)
{
    rp_tz_zone search, **res, *searchp=&search;

    search.timezone_name=tzname;
    res=bsearch(&searchp, tz->zones, tz->nzones, sizeof(rp_tz_zone*), cmp_tz);
    if(!res)
        return NULL;
    return *res;
}

rp_tz_zone_entry *rp_tz_find_zone_entry(rp_timezones *tz, char *tzname)
{
    rp_tz_zone *res = rp_tz_find_zone(tz, tzname);

    if(!res)
        return NULL;

    return rp_tz_get_entry(res, NULL);
}


#ifdef RP_USING_DUKTAPE
#undef TEST
#endif

#ifdef TEST
void printabbr(rp_tz_abbr *abbr_s)
{
    int j=0;
    printf("%s (%sambiguous):\n", abbr_s->abbr, abbr_s->ambiguous?"":"un");
    for(j=0;j<abbr_s->nentries;j++)
    {
        printf("    %d from %s\n",
            abbr_s->gmtoffs[j], abbr_s->tz_zones[j]->timezone_name);
    }
}

void printabbrs(rp_timezones *tz)
{
    rp_tz_abbr *abbr_s;
    printf("\n--------------\n%d abbreviations\n", tz->nabbreviations);
    rp_tz_foreach_abbr(tz, abbr_s)
    {
        printabbr(abbr_s);
    }
}


void printzone(rp_tz_zone *mzone)
{
    char *name;
    rp_tz_zone_entry *zone =  rp_tz_get_entry(mzone, &name);


    if(strcmp(name, zone->timezone_name))
        printf("Timezone: %s -> %s\n", name, zone->timezone_name);
    else
        printf("Timezone: %s\n", name);

    printf("Number of transitions: %d\n", zone->timecnt);
    printf("Number of types: %d\n", zone->typecnt);

    for (int i = 0; i < zone->timecnt; i++) {
        time_t t = zone->transitions[i];
        struct tm *tm_zone = gmtime(&t);
        printf("Transition %d(%d): %s", i, zone->types[i], asctime(tm_zone));
    }

    for (int i = 0; i < zone->typecnt; i++) {
        printf("Type %d: GMT offset: %d, DST: %d, Abbreviation: %s\n",
               i, zone->ttinfo[i].gmtoff, zone->ttinfo[i].isdst, &zone->abbrs[zone->ttinfo[i].abbrind]);
    }
}


#define usage() do{\
    fprintf(stderr, "%s:\n\
    -d                   - dump all\n\
    -l [\"zones\"|\"abbrs\"] - \n\
    -a abbr              - e.g. -a 'PST'\n\
    -z zone_name         - e.g. -z 'America/Los_Angeles'\n",argv[0]);\
    exit(1);\
}while(0)

int main(int argc, char *argv[]) {

    rp_timezones *tz = rp_tz_load_timezones(NULL);

    if(argc > 1)
    {
        if(*argv[1] != '-')
            usage();
        switch (argv[1][1])
        {
            case 'l':
            {
                if(!strcmp(argv[2], "zones"))
                {
                    rp_tz_zone *zone;
                    rp_tz_foreach_zone(tz, zone)
                    {
                        printf("%s\n", zone->timezone_name);
                    }
                }
                else if(!strcmp(argv[2], "abbrs"))
                {
                    rp_tz_abbr *abbr_s;
                    rp_tz_foreach_abbr(tz, abbr_s)
                    {
                        printf("%s\n", abbr_s->abbr);
                    }
                }
                else
                    usage();
                break;
            }
            case 'a':
            {
                rp_tz_abbr *res = rp_tz_find_abbr(tz, argv[2]);
                if(res)
                    printabbr(res);
                else
                    printf("time zone abbreviation '%s' not found\n", argv[2]);
                break;
            }
            case 'd':
            {
                rp_tz_zone *zone;
                printf("%d zones\n", (int)tz->nzones);

                rp_tz_foreach_zone(tz,zone)
                    printzone(zone);

                printabbrs(tz);
                break;
            }
            case '?':
            case 'h':
                usage();
            case 'z':
            {
                rp_tz_zone *res = rp_tz_find_zone(tz, argv[2]);
                if(res)
                    printzone(res);
                else
                    printf("time zone '%s' not found\n", argv[2]);
                break;
            }
            default:
                usage();
        }
    }
    else
        usage();

    rp_tz_timezones_free(tz);

    return EXIT_SUCCESS;
}

#endif

/* Load one zone by name ("America/Los_Angeles") from the zoneinfo directory
   `path` (NULL: the default one), without scanning the directory as
   rp_tz_load_timezones() does.  NULL if there is no such zone file.  The
   caller owns the entry. */
rp_tz_zone_entry *rp_tz_load_zone(const char *path, const char *name)
{
    char p[PATH_MAX];
    int n;

    if (!name || !*name || name[0] == '/' || name[0] == '\\' || strstr(name, "..") || strchr(name, ':'))
        return NULL;
    if (!path)
#ifdef _WIN32
        path = rp_tz_default_path();
#else
        path = RP_TIMEZONE_PATH;
#endif
    n = snprintf(p, sizeof(p), "%s/%s", path, name);
    if (n < 0 || n >= (int)sizeof(p))
        return NULL;
    return (rp_tz_zone_entry *)extract_timezone_info(p, (int)strlen(path) + 1);
}

#ifdef _WIN32
/* ---- local time on Windows, from the tz database --------------------------
   The C runtime knows one daylight-saving rule (today's) and applies it to
   every year, and it has no zone abbreviations, only Windows' long names
   ("Pacific Standard Time").  rampart ships the tz database, so its compat
   layer asks here instead (rpc_set_localtime_provider(), set in main()):
   the same answers as localtime() on the other platforms, for 1901-2037.
   Outside that range, or when the zone cannot be found, this declines and
   the compat layer falls back to what Windows itself knows.

   The zone is $TZ when that names a zone file ("Europe/Paris", "EST5EDT",
   "UTC"), else the Windows time zone setting mapped to its tz name. */

/* Windows time zone key -> tz database name (CLDR windowsZones, the
   territory-neutral "001" entry); alt is an older name for the same zone,
   tried when the first is not in the installed database. */
static const struct { const char *win, *tz, *alt; } rp_tz_win_zones[] = {
    { "Dateline Standard Time", "Etc/GMT+12", NULL },
    { "UTC-11", "Etc/GMT+11", NULL },
    { "Aleutian Standard Time", "America/Adak", NULL },
    { "Hawaiian Standard Time", "Pacific/Honolulu", NULL },
    { "Marquesas Standard Time", "Pacific/Marquesas", NULL },
    { "Alaskan Standard Time", "America/Anchorage", NULL },
    { "UTC-09", "Etc/GMT+9", NULL },
    { "Pacific Standard Time (Mexico)", "America/Tijuana", NULL },
    { "UTC-08", "Etc/GMT+8", NULL },
    { "Pacific Standard Time", "America/Los_Angeles", NULL },
    { "US Mountain Standard Time", "America/Phoenix", NULL },
    { "Mountain Standard Time (Mexico)", "America/Mazatlan", NULL },
    { "Mountain Standard Time", "America/Denver", NULL },
    { "Yukon Standard Time", "America/Whitehorse", NULL },
    { "Central America Standard Time", "America/Guatemala", NULL },
    { "Central Standard Time", "America/Chicago", NULL },
    { "Easter Island Standard Time", "Pacific/Easter", NULL },
    { "Central Standard Time (Mexico)", "America/Mexico_City", NULL },
    { "Canada Central Standard Time", "America/Regina", NULL },
    { "SA Pacific Standard Time", "America/Bogota", NULL },
    { "Eastern Standard Time (Mexico)", "America/Cancun", NULL },
    { "Eastern Standard Time", "America/New_York", NULL },
    { "Haiti Standard Time", "America/Port-au-Prince", NULL },
    { "Cuba Standard Time", "America/Havana", NULL },
    { "US Eastern Standard Time", "America/Indiana/Indianapolis", "America/Indianapolis" },
    { "Turks And Caicos Standard Time", "America/Grand_Turk", NULL },
    { "Paraguay Standard Time", "America/Asuncion", NULL },
    { "Atlantic Standard Time", "America/Halifax", NULL },
    { "Venezuela Standard Time", "America/Caracas", NULL },
    { "Central Brazilian Standard Time", "America/Cuiaba", NULL },
    { "SA Western Standard Time", "America/La_Paz", NULL },
    { "Pacific SA Standard Time", "America/Santiago", NULL },
    { "Newfoundland Standard Time", "America/St_Johns", NULL },
    { "Tocantins Standard Time", "America/Araguaina", NULL },
    { "E. South America Standard Time", "America/Sao_Paulo", NULL },
    { "SA Eastern Standard Time", "America/Cayenne", NULL },
    { "Argentina Standard Time", "America/Argentina/Buenos_Aires", "America/Buenos_Aires" },
    { "Greenland Standard Time", "America/Nuuk", "America/Godthab" },
    { "Montevideo Standard Time", "America/Montevideo", NULL },
    { "Magallanes Standard Time", "America/Punta_Arenas", NULL },
    { "Saint Pierre Standard Time", "America/Miquelon", NULL },
    { "Bahia Standard Time", "America/Bahia", NULL },
    { "UTC-02", "Etc/GMT+2", NULL },
    { "Mid-Atlantic Standard Time", "Etc/GMT+2", NULL },
    { "Azores Standard Time", "Atlantic/Azores", NULL },
    { "Cape Verde Standard Time", "Atlantic/Cape_Verde", NULL },
    { "UTC", "Etc/UTC", "UTC" },
    { "GMT Standard Time", "Europe/London", NULL },
    { "Greenwich Standard Time", "Atlantic/Reykjavik", NULL },
    { "Sao Tome Standard Time", "Africa/Sao_Tome", NULL },
    { "Morocco Standard Time", "Africa/Casablanca", NULL },
    { "W. Europe Standard Time", "Europe/Berlin", NULL },
    { "Central Europe Standard Time", "Europe/Budapest", NULL },
    { "Romance Standard Time", "Europe/Paris", NULL },
    { "Central European Standard Time", "Europe/Warsaw", NULL },
    { "W. Central Africa Standard Time", "Africa/Lagos", NULL },
    { "Jordan Standard Time", "Asia/Amman", NULL },
    { "GTB Standard Time", "Europe/Bucharest", NULL },
    { "Middle East Standard Time", "Asia/Beirut", NULL },
    { "Egypt Standard Time", "Africa/Cairo", NULL },
    { "E. Europe Standard Time", "Europe/Chisinau", NULL },
    { "Syria Standard Time", "Asia/Damascus", NULL },
    { "West Bank Standard Time", "Asia/Hebron", NULL },
    { "South Africa Standard Time", "Africa/Johannesburg", NULL },
    { "FLE Standard Time", "Europe/Kyiv", "Europe/Kiev" },
    { "Israel Standard Time", "Asia/Jerusalem", NULL },
    { "South Sudan Standard Time", "Africa/Juba", NULL },
    { "Kaliningrad Standard Time", "Europe/Kaliningrad", NULL },
    { "Sudan Standard Time", "Africa/Khartoum", NULL },
    { "Libya Standard Time", "Africa/Tripoli", NULL },
    { "Namibia Standard Time", "Africa/Windhoek", NULL },
    { "Arabic Standard Time", "Asia/Baghdad", NULL },
    { "Turkey Standard Time", "Europe/Istanbul", NULL },
    { "Arab Standard Time", "Asia/Riyadh", NULL },
    { "Belarus Standard Time", "Europe/Minsk", NULL },
    { "Russian Standard Time", "Europe/Moscow", NULL },
    { "E. Africa Standard Time", "Africa/Nairobi", NULL },
    { "Volgograd Standard Time", "Europe/Volgograd", NULL },
    { "Iran Standard Time", "Asia/Tehran", NULL },
    { "Arabian Standard Time", "Asia/Dubai", NULL },
    { "Astrakhan Standard Time", "Europe/Astrakhan", NULL },
    { "Azerbaijan Standard Time", "Asia/Baku", NULL },
    { "Russia Time Zone 3", "Europe/Samara", NULL },
    { "Mauritius Standard Time", "Indian/Mauritius", NULL },
    { "Saratov Standard Time", "Europe/Saratov", NULL },
    { "Georgian Standard Time", "Asia/Tbilisi", NULL },
    { "Caucasus Standard Time", "Asia/Yerevan", NULL },
    { "Afghanistan Standard Time", "Asia/Kabul", NULL },
    { "West Asia Standard Time", "Asia/Tashkent", NULL },
    { "Ekaterinburg Standard Time", "Asia/Yekaterinburg", NULL },
    { "Pakistan Standard Time", "Asia/Karachi", NULL },
    { "Qyzylorda Standard Time", "Asia/Qyzylorda", NULL },
    { "India Standard Time", "Asia/Kolkata", "Asia/Calcutta" },
    { "Sri Lanka Standard Time", "Asia/Colombo", NULL },
    { "Nepal Standard Time", "Asia/Kathmandu", "Asia/Katmandu" },
    { "Central Asia Standard Time", "Asia/Bishkek", "Asia/Almaty" },
    { "Bangladesh Standard Time", "Asia/Dhaka", NULL },
    { "Omsk Standard Time", "Asia/Omsk", NULL },
    { "Myanmar Standard Time", "Asia/Yangon", "Asia/Rangoon" },
    { "SE Asia Standard Time", "Asia/Bangkok", NULL },
    { "Altai Standard Time", "Asia/Barnaul", NULL },
    { "W. Mongolia Standard Time", "Asia/Hovd", NULL },
    { "North Asia Standard Time", "Asia/Krasnoyarsk", NULL },
    { "N. Central Asia Standard Time", "Asia/Novosibirsk", NULL },
    { "Tomsk Standard Time", "Asia/Tomsk", NULL },
    { "China Standard Time", "Asia/Shanghai", NULL },
    { "North Asia East Standard Time", "Asia/Irkutsk", NULL },
    { "Singapore Standard Time", "Asia/Singapore", NULL },
    { "W. Australia Standard Time", "Australia/Perth", NULL },
    { "Taipei Standard Time", "Asia/Taipei", NULL },
    { "Ulaanbaatar Standard Time", "Asia/Ulaanbaatar", NULL },
    { "Aus Central W. Standard Time", "Australia/Eucla", NULL },
    { "Transbaikal Standard Time", "Asia/Chita", NULL },
    { "Tokyo Standard Time", "Asia/Tokyo", NULL },
    { "North Korea Standard Time", "Asia/Pyongyang", NULL },
    { "Korea Standard Time", "Asia/Seoul", NULL },
    { "Yakutsk Standard Time", "Asia/Yakutsk", NULL },
    { "Cen. Australia Standard Time", "Australia/Adelaide", NULL },
    { "AUS Central Standard Time", "Australia/Darwin", NULL },
    { "E. Australia Standard Time", "Australia/Brisbane", NULL },
    { "AUS Eastern Standard Time", "Australia/Sydney", NULL },
    { "West Pacific Standard Time", "Pacific/Port_Moresby", NULL },
    { "Tasmania Standard Time", "Australia/Hobart", NULL },
    { "Vladivostok Standard Time", "Asia/Vladivostok", NULL },
    { "Lord Howe Standard Time", "Australia/Lord_Howe", NULL },
    { "Bougainville Standard Time", "Pacific/Bougainville", NULL },
    { "Russia Time Zone 10", "Asia/Srednekolymsk", NULL },
    { "Magadan Standard Time", "Asia/Magadan", NULL },
    { "Norfolk Standard Time", "Pacific/Norfolk", NULL },
    { "Sakhalin Standard Time", "Asia/Sakhalin", NULL },
    { "Central Pacific Standard Time", "Pacific/Guadalcanal", NULL },
    { "Russia Time Zone 11", "Asia/Kamchatka", NULL },
    { "New Zealand Standard Time", "Pacific/Auckland", NULL },
    { "UTC+12", "Etc/GMT-12", NULL },
    { "Fiji Standard Time", "Pacific/Fiji", NULL },
    { "Kamchatka Standard Time", "Asia/Kamchatka", NULL },
    { "Chatham Islands Standard Time", "Pacific/Chatham", NULL },
    { "UTC+13", "Etc/GMT-13", NULL },
    { "Tonga Standard Time", "Pacific/Tongatapu", NULL },
    { "Samoa Standard Time", "Pacific/Apia", NULL },
    { "Line Islands Standard Time", "Pacific/Kiritimati", NULL },
};

static rp_tz_zone_entry *rp_tz_win_zone = NULL;     /* NULL: decline */
static pthread_once_t rp_tz_win_once = PTHREAD_ONCE_INIT;

static void rp_tz_win_init(void)
{
    const char *tz = getenv("TZ");
    DYNAMIC_TIME_ZONE_INFORMATION d;
    char key[160];
    size_t i;

    if (tz && *tz == ':') tz++;
    if (tz && *tz)
    {
        /* a zone name, or one of the POSIX-style names the database has
           ("EST5EDT"); anything else is left to the C runtime's TZ parser */
        rp_tz_win_zone = rp_tz_load_zone(NULL, tz);
        return;
    }
    if (GetDynamicTimeZoneInformation(&d) == TIME_ZONE_ID_INVALID) return;
    /* "Adjust for daylight saving time automatically" turned off: Windows
       then keeps standard time all year, which the database does not model */
    if (d.DynamicDaylightTimeDisabled) return;
    if (!WideCharToMultiByte(CP_UTF8, 0, d.TimeZoneKeyName, -1, key, sizeof(key), NULL, NULL)) return;
    for (i = 0; i < sizeof(rp_tz_win_zones) / sizeof(rp_tz_win_zones[0]); i++)
    {
        if (strcmp(rp_tz_win_zones[i].win, key)) continue;
        rp_tz_win_zone = rp_tz_load_zone(NULL, rp_tz_win_zones[i].tz);
        if (!rp_tz_win_zone && rp_tz_win_zones[i].alt)
            rp_tz_win_zone = rp_tz_load_zone(NULL, rp_tz_win_zones[i].alt);
        return;
    }
}

/* The provider: offset from UTC in seconds, daylight flag and abbreviation
   in effect at t in the local zone.  0 on success, -1 to decline. */
int rp_tz_win_local(time_t t, long *gmtoff, int *isdst, const char **abbr)
{
    rp_tz_zone_entry *z;
    rp_tz_type *ty;
    int lo, hi, idx;

    pthread_once(&rp_tz_win_once, rp_tz_win_init);
    z = rp_tz_win_zone;
    if (!z || z->typecnt < 1) return -1;
    if (t > (time_t)INT32_MAX || t < (time_t)INT32_MIN) return -1;

    if (z->timecnt == 0 || t < (time_t)z->transitions[0])
    {
        /* before the first transition: the first standard-time type */
        idx = 0;
        for (lo = 0; lo < z->typecnt; lo++)
            if (!z->ttinfo[lo].isdst) { idx = lo; break; }
    }
    else
    {
        /* (the listed transitions run through 2037; t is within 32 bits,
           so the last one still applies) */
        lo = 0;
        hi = z->timecnt - 1;
        while (lo < hi)
        {
            int mid = (lo + hi + 1) / 2;
            if ((time_t)z->transitions[mid] <= t) lo = mid; else hi = mid - 1;
        }
        idx = z->types[lo];
        if (idx >= z->typecnt) return -1;
    }
    ty = &z->ttinfo[idx];
    if (ty->abbrind >= z->charcnt) return -1;
    *gmtoff = (long)ty->gmtoff;
    *isdst = ty->isdst ? 1 : 0;
    *abbr = z->abbrs + ty->abbrind;
    return 0;
}
#endif /* _WIN32 */
