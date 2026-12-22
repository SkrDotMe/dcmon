/* cli.h - command line and configuration file parsing */
#ifndef MON_CLI_H
#define MON_CLI_H

#include <stddef.h>
#include <stdint.h>

#define DCMON_VERSION   "1.2.0"
#define CLI_MAX_MOUNTS  16
#define CLI_MIN_IV_MS   100
#define CLI_MAX_IV_MS   60000

typedef struct {
    unsigned    interval_ms;
    const char *iface;
    const char *mounts[CLI_MAX_MOUNTS];
    unsigned    nmounts;
    int         all_mounts, no_colors, no_temps, no_gpu, ascii, stats;
    int         once, json, no_config, stream;
    unsigned    count;               /* --count: stream lines, 0 = endless */
    int         theme;               /* theme index, -1 = default        */
    int         background;          /* shared: 0 = terminal's, -1 = theme's */
    int         color;               /* shared: 0, 4, 8, 24 bits, -1 = detect */
    int         alert;               /* AL_* (alert.h), -1 = default     */
    const char *config;              /* --config FILE                */
    int32_t     temp_warn, temp_hot; /* millidegrees, 0 = automatic */
    unsigned    duration_s;          /* 0 = run until quit          */
    /* start-up state of the toggles: -1 = default, 0 off, 1 on      */
    int         ui_cores, ui_disk_details, ui_temp_details, ui_gpu;
    uint32_t    set;                 /* options given (bit per id)   */
} config_t;

enum { CLI_RUN, CLI_HELP, CLI_VERSION, CLI_ERROR };

int         cli_parse(int argc, char **argv, config_t *c, char *err, size_t errcap);
const char *cli_usage(void);

/* Merge a configuration file into c; options given on the command line
 * win.  path NULL = $XDG_CONFIG_HOME/dcmon/config or ~/.config/dcmon/config,
 * where a missing file is not an error.  Returns 0, or -1 with err set.
 * The file contents are kept in static storage that c points into. */
int         cli_config(config_t *c, const char *path, char *err, size_t errcap);

/* Fill in what neither the command line nor the configuration file said from
 * the settings that all dc programs share (dckit.h).  Call it last. */
struct dk_config;
void        cli_shared(config_t *c, const struct dk_config *shared);

/* default configuration file path ("" when HOME is not set) */
void        cli_config_path(char *out, size_t cap);

#endif
