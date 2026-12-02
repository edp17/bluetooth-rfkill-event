/******************************************************************************
 *
 * Copyright (c) 2014, Intel Corporation.

 * This program is free software; you can redistribute it and/or modify it
 * under the terms of version 2 of the GNU General Public License as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program; if not, write to the Free Software Foundation, Inc., 59
 * Temple Place - Suite 330, Boston, MA  02111-1307, USA.
 *
 *******************************************************************************/

/*******************************************************************************
 **
 ** Name:           bluetooth_rfkill_event.c
 **
 ** Description:    This program is listening rfkill event and detect when a
 **                 'power' rfkill interface is unblocked and trigger FW patch
 **                 download for detected chip.
 **
 *******************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <ctype.h>
#include <sys/poll.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <limits.h>
#include <getopt.h>
#include <syslog.h>
#include <stdarg.h>
#include <glib.h>
#include <bluetooth/bluetooth.h>
#include <bluetooth/hci.h>
#include <bluetooth/hci_lib.h>


enum patcher_type {
    PATCHER_BRCM_PATCHRAM_PLUS,
    PATCHER_HCIATTACH,
    PATCHER_COUNT
};

struct patcher_impl {
    const char *name;
    void (*generate_cmdline)();
};

static void brcm_patchram_plus_cmdline();
static void hciattach_cmdline();

static const struct patcher_impl patcher_impl[PATCHER_COUNT] = {
    { "brcm_patchram_plus", brcm_patchram_plus_cmdline },
    { "hciattach",          hciattach_cmdline }
};

enum rfkill_switch_type {
    BT_PWR,
    BT_HCI,
};

/* list of all supported chips:
   name is defined in the kernel driver implementing rfkill interface for power */
#define BCM_RFKILL_NAME "bcm4330 Bluetooth\n"
#define BCM_43341_UART_DEV "/dev/ttyMFD0"
#define BD_ADD_FACTORY_FILE "/factory/bluetooth_address"
char factory_bd_add[18];
char default_bd_addr[18];

#define DEFAULT_CONFIG_FILE "/etc/firmware/bcm43341.conf"

#define HCIATTACH_TYPE_ID_DEFAULT "bcm43xx"

/* attempt to set hci dev UP */
#define MAX_RETRY 10

enum rfkill_operation {
    RFKILL_OP_ADD = 0,
    RFKILL_OP_DEL,
    RFKILL_OP_CHANGE,
    RFKILL_OP_CHANGE_ALL,
};

enum rfkill_type {
    RFKILL_TYPE_ALL = 0,
    RFKILL_TYPE_WLAN,
    RFKILL_TYPE_BLUETOOTH,
    RFKILL_TYPE_UWB,
    RFKILL_TYPE_WIMAX,
    RFKILL_TYPE_WWAN,
    RFKILL_TYPE_GPS,
    RFKILL_TYPE_FM,
    NUM_RFKILL_TYPES,
};

struct rfkill_event {
    unsigned int  idx;
    unsigned char type;
    unsigned char op;
    unsigned char soft, hard;
} __packed;

struct rfkill_switch {
    gchar *name;
    enum rfkill_switch_type type;
    union {
	struct {
	    int dev_id;
	} hci;
    };
};

/* HCI UART driver initialization utility; usually it takes care of FW patch download as well */
char hciattach[PATH_MAX];
char hciattach_options[PATH_MAX];
char hci_uart_default_dev[PATH_MAX] = BCM_43341_UART_DEV;

gboolean hci_dev_registered;
char *bt_module = NULL;
char *config_file = DEFAULT_CONFIG_FILE;
GHashTable *switch_hash = NULL; /* hash index to metadata about the switch */

struct main_opts {
    /* which patcher binary to use; default to brcm_patchram_plus */
    int         patcher;
    /* type or id of device */
    char*       type_id;
    /* 'fork' will keep running in background the hciattach utility; N/A if enable_hci is FALSE */
    gboolean    enable_fork;
    /* send enable Low Power Mode to Broadcom bluetooth controller; needed if power driver implements it */
    gboolean    enable_lpm;
    /* register the hci device */
    gboolean    enable_hci;
    /* raise hci on unblock */
    gboolean    up_hci;
    /* set UART baud rate */
    gboolean    set_baud_rate;
    int         baud_rate;
    /* download FW patch */
    gboolean    dl_patch;
    char*       fw_patch;
    /* UART device used for bluetooth; platform dependant */
    char*       uart_dev;
    /* Enable UART flow control */
    gboolean    flow;
    /* configure BD address */
    gboolean    set_bd;
    char*       bd_add;
    /* File containing bdaddr */
    char*       bdaddr_file;
    /* set SCO routing for audio interface */
    gboolean    set_scopcm;
    char*       scopcm;
    /* Delay before patchram download (microseconds) */
    gboolean    set_tosleep;
    char*       tosleep;
    /* Timeout for executing commands (seconds), 0 == unlimited */
    guint       exec_timeout;
    /* Don't do flush with hciattach */
    gboolean    no_flush;
    /* Enable lpm with hciattach */
    gboolean    use_lpm;
};

struct main_opts main_opts;

static const char * const supported_options[] = {
    "patcher",
    "type_id",
    "fork",
    "lpm",
    "reg_hci",
    "up_hci",
    "baud_rate",
    "fw_patch",
    "uart_dev",
    "flow",
    "scopcm",
    "tosleep",
    "exec_timeout",
    "bdaddr",
    "no_flush",
    "use_lpm"
};

static int log_debug = 0;
static int log_stderr = 0;

static void bt_log(int level, const char *format, ...)
    __attribute__((format(printf, 2, 3)));

static void bt_log(int level, const char *format, ...)
{
    static int log_open = 0;
    va_list ap;

    if (level == LOG_DEBUG && !log_debug)
        return;

    if (!log_open) {
        openlog("bluetooth_rfkill_event",
                (log_stderr ? LOG_PERROR : 0) | LOG_PID,
                LOG_DAEMON);
        log_open = 1;
    }

    va_start(ap, format);
    vsyslog(level, format, ap);
    va_end(ap);
}

#define DEBUG(fmt, args...) do {                        \
        bt_log(LOG_DEBUG, "%s(%s:%d): " fmt "\n",       \
            __FUNCTION__, __FILE__, __LINE__, ## args); \
    } while (0)

#define INFO(fmt, args...) do {                         \
        bt_log(LOG_INFO, "%s(%s:%d): " fmt "\n",        \
            __FUNCTION__, __FILE__, __LINE__, ## args); \
    } while (0)

#define WARN(fmt, args...) do {                         \
        bt_log(LOG_WARNING, "%s(%s:%d): " fmt "\n",     \
            __FUNCTION__, __FILE__, __LINE__, ## args); \
    } while (0)

#define ERROR(fmt, args...) do {                        \
        bt_log(LOG_ERR, "%s(%s:%d): " fmt "\n",         \
            __FUNCTION__, __FILE__, __LINE__, ## args); \
    } while (0)

#define FATAL(fmt, args...) do {                        \
        bt_log(LOG_ERR, "%s(%s:%d): " fmt "\n",         \
            __FUNCTION__, __FILE__, __LINE__, ## args); \
        exit(EXIT_FAILURE);                             \
    } while (0)

static void random_default_bdaddr(void)
{
	union {
		unsigned char c[6];
		unsigned int i[2];
	} data;
	int fd = -1;

	fd = open("/dev/random", O_RDONLY);
	if (fd < 0) {
		WARN("Cannot open /dev/random: %s (%d)",
			strerror(errno), errno);
		goto failed;
	}

	if (read(fd, data.c, 6) != 6) {
		WARN("Cannot read /dev/random: %s (%d)",
			errno ? strerror(errno) : "no errno", errno);
		goto failed;
	}

	goto out;

failed:
	/* Fallback */
	srand(time(NULL));
	data.i[0] = rand();
	data.i[1] = rand();

out:
	if (fd >= 0)
		close(fd);

	/* Make sure we're not using reserved LAP, see Baseband spec */
	if (data.c[3] == 0x9e && data.c[4] == 0x8b && data.c[5] < 0x40)
		data.c[5] += 0x40;

	snprintf(default_bd_addr, sizeof(default_bd_addr),
			"%02x:%02x:%02x:%02x:%02x:%02x",
			data.c[0], data.c[1], data.c[2],
			data.c[3], data.c[4], data.c[5]);
}

static void switch_free(gpointer data)
{
    struct rfkill_switch *s = data;
    g_free(s->name);
    g_free(s);
}

static const char *op2string(enum rfkill_operation op)
{
    switch (op) {
    case RFKILL_OP_ADD: return "ADD";
    case RFKILL_OP_DEL: return "DEL";
    case RFKILL_OP_CHANGE: return "CHANGE";
    case RFKILL_OP_CHANGE_ALL: return "CHANGE_ALL";
    default: return NULL;
    }
}

static const char *type2string(enum rfkill_type type)
{
    switch(type) {
    case RFKILL_TYPE_ALL: return "ALL";
    case RFKILL_TYPE_WLAN: return "WLAN";
    case RFKILL_TYPE_BLUETOOTH: return "BLUETOOTH";
    case RFKILL_TYPE_UWB: return "UWB";
    case RFKILL_TYPE_WIMAX: return "WIMAX";
    case RFKILL_TYPE_WWAN: return "WWAN";
    case RFKILL_TYPE_GPS: return "GPS";
    case RFKILL_TYPE_FM: return "FM";
    default: return NULL;
    }
}

#define PIPE_READ 0
#define PIPE_WRITE 1

static void reap_exited_children(void)
{
    int status;
    pid_t pid;

    do {
        pid = waitpid(-1, &status, WNOHANG);
        if (pid > 0)
            DEBUG("Reaped deferred child %d", pid);
    } while (pid > 0 || (pid < 0 && errno == EINTR));
}

static int terminate(pid_t pid)
{
    int i, status;
    pid_t r;

    if (kill(pid, SIGKILL) < 0 && errno != ESRCH)
        WARN("Cannot kill pid %d: %s", pid, strerror(errno));

    for (i = 0; i < 20; i++) {
        r = waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD))
            return W_EXITCODE(0, SIGKILL);
        if (r < 0 && errno != EINTR) {
            WARN("Cannot reap pid %d: %s", pid, strerror(errno));
            break;
        }
        usleep(100 * 1000);
    }

    WARN("Child %d not yet reaped; deferring cleanup", pid);
    return W_EXITCODE(0, SIGKILL);
}

static int system_timeout(char *cmd)
{
    int pipes[3][2]  = {
	{ -1, -1 }, { -1, -1 }, { -1, -1 }
    };
    int i, j;
    pid_t child;
    gchar **argv = NULL;
    GError *parse_error = NULL;
    int r = W_EXITCODE(EXIT_FAILURE, 0);

    reap_exited_children();
    DEBUG("command %s timeout %d", cmd, main_opts.exec_timeout);

    if (!g_shell_parse_argv(cmd, NULL, &argv, &parse_error)) {
        WARN("Cannot parse command: %s", parse_error->message);
        g_error_free(parse_error);
        goto out;
    }

    if (pipe(pipes[0]) < 0 ||
	pipe(pipes[1]) < 0 ||
	pipe(pipes[2]) < 0) {
	WARN("Can't create pipes for child process communication: %s(%d)",
	     strerror(errno), errno);
	goto out;
    }

    for (i = 0; i < 3; i++) {
	for (j = 0; j < 2; j++) {
	    int flags = fcntl(pipes[i][j], F_GETFL, 0);
	    if (flags < 0 ||
		fcntl(pipes[i][j], F_SETFL, flags | O_NONBLOCK) < 0) {
		WARN("Can't set pipes non-blocking: %s(%d)",
		     strerror(errno), errno);
		goto out;
	    }
	}
    }

    child = fork();
    if (child < 0) {
	WARN("Can't create child process: %s(%d)", strerror(errno), errno);
	goto out;

    } else if (child == 0) {

	close(pipes[0][PIPE_WRITE]);
	close(pipes[1][PIPE_READ]);
	close(pipes[2][PIPE_READ]);
        pipes[0][PIPE_WRITE] = pipes[1][PIPE_READ] = pipes[2][PIPE_READ] = -1;

	if (dup2(pipes[0][PIPE_READ], 0) < 0 ||
	    dup2(pipes[1][PIPE_WRITE], 1) < 0 ||
	    dup2(pipes[2][PIPE_WRITE], 2) < 0) {
	    WARN("Can't set up stdio in child process: %s(%d)",
		 strerror(errno), errno);
	    exit(EXIT_FAILURE);
	}

	/* Close the original pipe descriptors after dup2(). */
        for (i = 0; i < 3; i++)
            for (j = 0; j < 2; j++)
                if (pipes[i][j] > STDERR_FILENO)
                    close(pipes[i][j]);

	if (execvp(argv[0], argv) < 0) {
	    WARN("Can't execute command '%s': %s(%d)",
		 cmd, strerror(errno), errno);
	    exit(EXIT_FAILURE);
	}

	/* NOTREACHED -- execvp won't return on success */

    } else {
	struct timeval stop;

	DEBUG("Forked child process %d", child);

	close(pipes[0][PIPE_READ]);
	close(pipes[1][PIPE_WRITE]);
	close(pipes[2][PIPE_WRITE]);
	pipes[0][PIPE_READ] = pipes[1][PIPE_WRITE] = pipes[2][PIPE_WRITE] = -1;

	if (main_opts.exec_timeout) {
	    gettimeofday(&stop, NULL);
	    stop.tv_sec += main_opts.exec_timeout;
	}

	while(1) {
	    struct timeval now;
	    struct timeval delay;
	    fd_set readfds;
	    char buf[PIPE_BUF];
	    int n, status;
	    int maxfd = -1;

	    if (main_opts.exec_timeout) {
		gettimeofday(&now, NULL);
		if (now.tv_sec > stop.tv_sec ||
		    (now.tv_sec == stop.tv_sec && now.tv_usec > stop.tv_usec)) {
		    WARN("Command %s (pid %d) timeout exceeded, killing it.",
			 cmd, child);
		    r = terminate(child);
		    goto out;
		}
	    }

	    FD_ZERO(&readfds);
	    if (pipes[1][PIPE_READ] >= 0) {
		maxfd = MAX(maxfd, pipes[1][PIPE_READ]);
		FD_SET(pipes[1][PIPE_READ], &readfds);
	    }
	    if (pipes[2][PIPE_READ] >= 0) {
		maxfd = MAX(maxfd, pipes[2][PIPE_READ]);
		FD_SET(pipes[2][PIPE_READ], &readfds);
	    }

	    if (main_opts.exec_timeout) {
		unsigned long long delay_usec =
		    1000000ULL*stop.tv_sec + stop.tv_usec -
		    1000000ULL*now.tv_sec - now.tv_usec;
		if (delay_usec > 1000000)
		    delay_usec = 1000000;
		delay.tv_sec = delay_usec/1000000;
		delay.tv_usec = delay_usec%1000000;
	    } else {
		delay.tv_sec = 1;
		delay.tv_usec = 0;
	    }

	    switch (select(maxfd + 1, &readfds, NULL, NULL, &delay)) {

	    case -1:
		WARN("Error while waiting for pid %d: %s(%d)",
		     child, strerror(errno), errno);
		r = terminate(child);
		goto out;

	    case 0:
		break;

	    default:
		if (pipes[1][PIPE_READ] >= 0 &&
            FD_ISSET(pipes[1][PIPE_READ], &readfds)) {
		    n = read(pipes[1][PIPE_READ], buf, PIPE_BUF);
		    if (n > 0)
			DEBUG("pid %d: %.*s", child, n, buf);
		    else if (n == 0) {
			DEBUG("pid %d stdout end of file", child);
			close(pipes[1][PIPE_READ]);
			pipes[1][PIPE_READ] = -1;
		    }
		}

		if (pipes[2][PIPE_READ] >= 0 &&
            FD_ISSET(pipes[2][PIPE_READ], &readfds)) {
		    n = read(pipes[2][PIPE_READ], buf, PIPE_BUF);
		    if (n > 0)
			DEBUG("pid %d: %.*s", child, n, buf);
		    else if (n == 0) {
			DEBUG("pid %d stderr end of file", child);
			close(pipes[2][PIPE_READ]);
			pipes[2][PIPE_READ] = -1;
		    }
		}
	    }

	    if (waitpid(child, &status, WNOHANG) == child) {
		DEBUG("Child %d status changed.", child);

		if (WIFEXITED(status)) {
		    DEBUG("Child %d exited %ssuccessfully", child,
			  WEXITSTATUS(status) ? "un" : "");
		} else if (WIFSIGNALED(status)) {
		    DEBUG("Child %d terminated with signal %d",
			  child, WTERMSIG(status));
		}

		r = status;
		goto out;
	    }
	}
    }

out:
    for (i = 0; i < 3; i++)
	for (j = 0; j < 2; j++)
	    if (pipes[i][j] >= 0)
		close(pipes[i][j]);

    g_strfreev(argv);
    return r;
}

void init_config()
{
    memset(&main_opts, 0, sizeof(main_opts));

    main_opts.patcher = PATCHER_BRCM_PATCHRAM_PLUS;
    main_opts.type_id = NULL;
    main_opts.enable_fork = TRUE;
    main_opts.enable_lpm = TRUE;
    main_opts.enable_hci = FALSE;
    main_opts.up_hci = TRUE;
    main_opts.set_baud_rate = FALSE;
    main_opts.dl_patch = FALSE;
    main_opts.set_bd = FALSE;
    main_opts.set_scopcm = FALSE;
    main_opts.set_tosleep = FALSE;
    main_opts.tosleep = NULL;
    main_opts.exec_timeout = 0;
    main_opts.no_flush = FALSE;
    main_opts.use_lpm = FALSE;
}

GKeyFile *load_config(const char *file)
{
    GError *err = NULL;
    GKeyFile *keyfile;

    keyfile = g_key_file_new();

    g_key_file_set_list_separator(keyfile, ',');

    if (!g_key_file_load_from_file(keyfile, file, 0, &err)) {
        if (!g_error_matches(err, G_FILE_ERROR, G_FILE_ERROR_NOENT))
            FATAL("Parsing %s failed: %s", file, err->message);
        g_error_free(err);
        g_key_file_free(keyfile);
        return NULL;
    }

    return keyfile;
}

void check_config(GKeyFile *config)
{
    char **keys;
    int i;

    if (!config)
        return;

    keys = g_key_file_get_groups(config, NULL);

    for (i = 0; keys != NULL && keys[i] != NULL; i++) {
        if (!g_str_equal(keys[i], "General"))
            WARN("Unknown group %s in main.conf", keys[i]);
    }

    g_strfreev(keys);

    keys = g_key_file_get_keys(config, "General", NULL, NULL);

    for (i = 0; keys != NULL && keys[i] != NULL; i++) {
        gboolean found;
        unsigned int j;

        found = FALSE;
        for (j = 0; j < G_N_ELEMENTS(supported_options); j++) {
            if (g_str_equal(keys[i], supported_options[j])) {
                found = TRUE;
                break;
            }
        }

        if (!found)
            WARN("Unknown key %s in main.conf", keys[i]);
    }

    g_strfreev(keys);
}

void parse_config(GKeyFile *config)
{
    GError *err = NULL;
    char *str;
    int val;
    gboolean boolean;

    if (!config)
        return;

    check_config(config);

    str = g_key_file_get_string(config, "General", "patcher", &err);
    if (err) {
        g_clear_error(&err);
    } else {
        unsigned i;
        for (i = 0; i < PATCHER_COUNT; i++) {
            if (!strcmp(str, patcher_impl[i].name)) {
                main_opts.patcher = i;
                break;
            }
        }
        g_free(str);
    }

    boolean = g_key_file_get_boolean(config, "General", "fork", &err);
    if (err) {
        g_clear_error(&err);
    } else
        main_opts.enable_fork = boolean;

    boolean = g_key_file_get_boolean(config, "General", "lpm", &err);
    if (err) {
        g_clear_error(&err);
    } else
        main_opts.enable_lpm = boolean;

    boolean = g_key_file_get_boolean(config, "General", "reg_hci", &err);
    if (err) {
        g_clear_error(&err);
    } else
        main_opts.enable_hci = boolean;

    boolean = g_key_file_get_boolean(config, "General", "up_hci", &err);
    if (err) {
        g_clear_error(&err);
    } else
        main_opts.up_hci = boolean;

    val = g_key_file_get_integer(config, "General", "baud_rate", &err);
    if (err) {
        g_clear_error(&err);
    } else {
        main_opts.baud_rate = val;
        main_opts.set_baud_rate = TRUE;
    }

    str = g_key_file_get_string(config, "General", "fw_patch", &err);
    if (err) {
        g_clear_error(&err);
    } else {
        g_free(main_opts.fw_patch);
        main_opts.fw_patch = str;
        main_opts.dl_patch = TRUE;
    }

    str = g_key_file_get_string(config, "General", "uart_dev", &err);
    if (err) {
        g_clear_error(&err);
        main_opts.uart_dev = hci_uart_default_dev;
    } else {
        g_free(main_opts.uart_dev);
        main_opts.uart_dev = str;
    }

    str = g_key_file_get_string(config, "General", "scopcm", &err);
    if (err) {
        g_clear_error(&err);
    } else {
        g_free(main_opts.scopcm);
        main_opts.scopcm = str;
        main_opts.set_scopcm = TRUE;
    }

    str = g_key_file_get_string(config, "General", "tosleep", &err);
    if (err) {
        g_clear_error(&err);
    } else {
        main_opts.set_tosleep = TRUE;
        g_free(main_opts.tosleep);
        main_opts.tosleep = str;
    }

    val = g_key_file_get_integer(config, "General", "exec_timeout", &err);
    if (err) {
        g_clear_error(&err);
    } else {
        main_opts.exec_timeout = val;
    }

    str = g_key_file_get_string(config, "General", "bdaddr", &err);
    if (err) {
        g_clear_error(&err);
	g_free(main_opts.bdaddr_file);
        main_opts.bdaddr_file = NULL;
    } else {
        g_free(main_opts.bdaddr_file);
        main_opts.bdaddr_file = str;
    }

    str = g_key_file_get_string(config, "General", "type_id", &err);
    if (err) {
        g_clear_error(&err);
    } else {
        g_free(main_opts.type_id);
        main_opts.type_id = str;
    }

    val = g_key_file_get_integer(config, "General", "flow", &err);
    if (err) {
        g_clear_error(&err);
    } else {
        main_opts.flow = val;
    }

    boolean = g_key_file_get_boolean(config, "General", "no_flush", &err);
    if (err) {
        g_clear_error(&err);
    } else {
        main_opts.no_flush = boolean;
    }

    boolean = g_key_file_get_boolean(config, "General", "use_lpm", &err);
    if (err) {
        g_clear_error(&err);
    } else {
        main_opts.use_lpm = boolean;
    }
}

gboolean check_bd_format(const char* bd_add)
{
    int i, len;

    len = strlen(bd_add);

    if (len != 17)
        return FALSE;

    for (i = 0 ; i < len; i++)
    {
        /* check that format is xx:xx: ... etc. */
        if ((isxdigit(bd_add[i]) && i%3 != 2) ||
            (bd_add[i] == ':' && i%3 == 2))
        {
            ;
        }
        else
        {
            return FALSE;
        }
    }

    return TRUE;
}

void load_bd_add(void)
{
    FILE *fp;
    int ret;

    fp = fopen(main_opts.bdaddr_file
	       ? main_opts.bdaddr_file
	       : BD_ADD_FACTORY_FILE, "r");

    /* if BD add file has not been provisioned use default one */
    if (fp == NULL)
    {
	WARN("Can't open Bluetooth address file %s",
	      main_opts.bdaddr_file
	      ? main_opts.bdaddr_file
	      : BD_ADD_FACTORY_FILE);

        memcpy(factory_bd_add, default_bd_addr, sizeof(factory_bd_add));
        main_opts.bd_add = factory_bd_add;
        main_opts.set_bd = TRUE;
        return;
    }

    ret = fscanf(fp, "%17c", factory_bd_add);

    /* if factory BD address is not well formatted or not present use default one*/
    if (!(ret == 1 && check_bd_format(factory_bd_add)))
    {
        memcpy(factory_bd_add, default_bd_addr, sizeof(factory_bd_add));
    }
    main_opts.bd_add = factory_bd_add;
    main_opts.set_bd = TRUE;

    fclose(fp);

}

static void brcm_patchram_plus_cmdline()
{
    char *cur = hciattach_options;
    const char *end = hciattach_options + sizeof(hciattach_options);

    /* set always configured options: use same configured baud-rate also for download, and ignore first 2 bytes (needed by bcm43341 and more recent brcm bt chip) */
    cur += snprintf(cur, end-cur, "%s", "--use_baudrate_for_download --no2bytes");

    /* concatenate configured options */
    if ((cur < end) && (main_opts.enable_fork)) {
        cur += snprintf(cur, end-cur," %s", "--enable_fork");
    }
    if ((cur < end) && (main_opts.enable_lpm)) {
        cur += snprintf(cur, end-cur," %s", "--enable_lpm");
    }
    if ((cur < end) && (main_opts.enable_hci)) {
        cur += snprintf(cur, end-cur," %s", "--enable_hci");
    }
    if ((cur < end) && (main_opts.set_baud_rate)) {
        cur += snprintf(cur, end-cur," --baudrate %d", main_opts.baud_rate);
    }
    if ((cur < end) && (main_opts.dl_patch)) {
        cur += snprintf(cur, end-cur," --patchram %s", main_opts.fw_patch);
    }
    if ((cur < end) && (main_opts.set_bd)) {
        cur += snprintf(cur, end-cur," --bd_addr %s", main_opts.bd_add);
    }
    if ((cur < end) && (main_opts.set_scopcm)) {
        cur += snprintf(cur, end-cur," --scopcm %s", main_opts.scopcm);
    }
    if ((cur < end) && (main_opts.tosleep)) {
        cur += snprintf(cur, end-cur," --tosleep %s", main_opts.tosleep);
    }
    if ((cur < end) && log_debug) {
        cur += snprintf(cur, end-cur," -d");
    }
    if ((cur < end)) {
        cur += snprintf(cur, end-cur, " %s", main_opts.uart_dev);
    }
}

static const char *tosleep_value()
{
    if (!main_opts.tosleep)
        return "";
    else if (!strcmp(main_opts.tosleep, "0") || !strcmp(main_opts.tosleep, "false"))
        return "nosleep";
    else
        return "sleep";
}

static void hciattach_cmdline()
{
    char *cur = hciattach_options;
    const char *end = hciattach_options + sizeof(hciattach_options);

    if (main_opts.no_flush) cur += snprintf(cur, end-cur, " -d");
    if (main_opts.use_lpm)  cur += snprintf(cur, end-cur, " -m");
    cur += snprintf(cur, end-cur, " %s", main_opts.uart_dev);
    cur += snprintf(cur, end-cur, " %s", main_opts.type_id ? main_opts.type_id : HCIATTACH_TYPE_ID_DEFAULT);
    cur += snprintf(cur, end-cur, " %d", main_opts.baud_rate);
    cur += snprintf(cur, end-cur, " %s", main_opts.flow ? "flow" : "noflow");
    if (main_opts.set_tosleep)
        cur += snprintf(cur, end-cur, " %s", tosleep_value());
    cur += snprintf(cur, end-cur," %s", main_opts.bd_add);
}

void read_config(char* file)
{
    GKeyFile *config;

    /* set first default values and then load configured ones */
    init_config();
    config = load_config(file);
    parse_config(config);
    load_bd_add();

    patcher_impl[main_opts.patcher].generate_cmdline();
    if (config)
        g_key_file_unref(config);
}

static int patcher_processes(int sig)
{
    GDir *dir;
    const gchar *entry;
    char comm[16];
    int count = 0;

    if (!hciattach[0])
        return 0;

    reap_exited_children();
    snprintf(comm, sizeof(comm), "%.15s", hciattach);
    dir = g_dir_open("/proc", 0, NULL);
    if (!dir) {
        ERROR("Cannot inspect /proc for patcher processes");
        return -1;
    }

    while ((entry = g_dir_read_name(dir)) != NULL) {
        char *end, *open_paren, *close_paren, *stat = NULL;
        char path[128];
        char state;
        long pid = strtol(entry, &end, 10);

        if (!*entry || *end || pid <= 1 || pid > INT_MAX)
            continue;

        snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
        if (!g_file_get_contents(path, &stat, NULL, NULL))
            continue;

        open_paren = strchr(stat, '(');
        close_paren = strrchr(stat, ')');
        if (!open_paren || !close_paren || close_paren <= open_paren ||
            close_paren[1] != ' ' || close_paren[2] == '\0') {
            g_free(stat);
            continue;
        }

        state = close_paren[2];
        *close_paren = '\0';
        if (strcmp(open_paren + 1, comm) != 0 ||
            state == 'Z' || state == 'X' || state == 'x') {
            g_free(stat);
            continue;
        }
        g_free(stat);

        {
            gchar *cmdline = NULL;
            gsize length = 0;
            snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
            if (g_file_get_contents(path, &cmdline, &length, NULL) &&
                length && cmdline[0]) {
                gchar *base = g_path_get_basename(cmdline);
                gboolean match = !strcmp(base, hciattach);
                g_free(base);
                g_free(cmdline);
                if (!match)
                    continue;
            } else {
                g_free(cmdline);
            }
        }

        count++;
        if (sig) {
            INFO("Sending signal %d to patcher pid %ld (state %c)",
                 sig, pid, state);
            if (kill((pid_t)pid, sig) < 0 && errno != ESRCH)
                WARN("Cannot signal patcher pid %ld: %s", pid, strerror(errno));
        }
    }

    g_dir_close(dir);
    return count;
}

gboolean is_patcher_up()
{
    /* On inspection failure, do not risk starting a second patcher. */
    return patcher_processes(0) != 0;
}

static gboolean wait_patcher_gone(void)
{
    int i;

    for (i = 0; i < 20; i++) {
        if (patcher_processes(0) == 0)
            return TRUE;
        usleep(100 * 1000);
    }
    return patcher_processes(0) == 0;
}

void free_hci()
{
    int count = patcher_processes(SIGTERM);

    if (count == 0)
        return;
    if (count < 0)
        return;
    if (wait_patcher_gone()) {
        INFO("Patcher stopped");
        return;
    }

    WARN("Patcher did not exit after SIGTERM; escalating to SIGKILL");
    patcher_processes(SIGKILL);
    if (!wait_patcher_gone())
        ERROR("Live patcher remains after SIGKILL; refusing a second attachment");
    else
        INFO("Patcher stopped after SIGKILL");
}

static gboolean hci_present(void)
{
    return g_file_test("/sys/class/bluetooth/hci0",
                       G_FILE_TEST_EXISTS);
}

static gboolean wait_hci_state(gboolean present)
{
    int i;

    for (i = 0; i < 20; i++) {
        if (hci_present() == present)
            return TRUE;

        usleep(100 * 1000);
    }

    return hci_present() == present;
}

gboolean attach_hci()
{
    char hci_execute[PATH_MAX * 2];
    int r;
    gboolean patcher_started;

    DEBUG("");

    snprintf(hci_execute, sizeof(hci_execute), "%s %s", hciattach, hciattach_options);

    r = system_timeout(hci_execute);
    patcher_started = WIFEXITED(r) && !WEXITSTATUS(r);
    INFO("executing %s %s", hci_execute,
         patcher_started ? "succeeded" : "failed");

    hci_dev_registered = FALSE;

    if (!patcher_started) {
        ERROR("Patcher execution failed");
        return FALSE;
    }

    if (main_opts.enable_hci) {
        if (!wait_hci_state(TRUE)) {
            ERROR("Patcher exited successfully but HCI is missing");
            return FALSE;
        }

        hci_dev_registered = TRUE;
    }

    return TRUE;
}

void up_hci(int hci_idx)
{
    int sk, i;
    struct hci_dev_info hci_info;

    DEBUG("%d", hci_idx);

    sk = socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);

    if (sk < 0)
    {
        ERROR("Failed to create bluetooth hci socket (%s/%d)",
              strerror(errno), errno);
        return;
    }

    memset(&hci_info, 0, sizeof(hci_info));
    hci_info.dev_id = hci_idx;

    for (i = 0;  i < MAX_RETRY; i++)
    {
	DEBUG("Checking %d/%d", i+1, MAX_RETRY);

        if (ioctl(sk, HCIGETDEVINFO, (void *) &hci_info) < 0)
        {
            ERROR("Failed to get HCI device %d information (%s/%d)",
                  hci_idx, strerror(errno), errno);
            /* sleep 100ms */
            usleep(100*1000);
            continue;
        }

        if (hci_test_bit(HCI_RUNNING, &hci_info.flags) && !hci_test_bit(HCI_INIT, &hci_info.flags))
        {
	    DEBUG("HCI device %d running and initialized", hci_idx);

            /* check if kernel has already set device UP... */
            if (!hci_test_bit(HCI_UP, &hci_info.flags))
            {
		struct hci_dev_req dev_req;

		DEBUG("HCI device %d not yet up", hci_idx);

		dev_req.dev_id = hci_idx;
		dev_req.dev_opt = HCI_LM_ACCEPT;
		if (ioctl(sk, HCISETLINKMODE, (unsigned long) &dev_req) < 0) {
		    ERROR("Failed to set hci device %d link mode", hci_idx);
		}

                if (ioctl(sk, HCIDEVUP, hci_idx) < 0)
                {
                    /* ignore if device is already UP and ready */
                    if (errno == EALREADY)
                        break;

                    ERROR("Failed to set hci device %d UP (%s/%d)",
                          hci_idx, strerror(errno), errno);
                }

		DEBUG("HCI device %d set up", hci_idx);

            } else
		DEBUG("HCI device %d already up", hci_idx);

            break;
        }

        /* sleep 100ms */
        usleep(100*1000);
    }

    close(sk);
}

/* calling this routine to be sure to have rfkill hci bluetooth interface unblocked:
   if user does:
   - 'rfkill block bluetooth' and then
   - 'rfkill unblock 2'
   once hci bluetooth is registered back it will be blocked */
static gboolean rfkill_set_index(unsigned int idx,
                                 gboolean block)
{
    int fd;
    gboolean ok;
    struct rfkill_event event;

    fd = open("/dev/rfkill", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        ERROR("Cannot open rfkill interface: %s",
              strerror(errno));
        return FALSE;
    }

    memset(&event, 0, sizeof(event));
    event.idx = idx;
    event.type = RFKILL_TYPE_BLUETOOTH;
    event.op = RFKILL_OP_CHANGE;
    event.soft = block;

    ok = write(fd, &event, sizeof(event)) == sizeof(event);

    if (!ok)
        ERROR("Failed to change rfkill index %u", idx);

    close(fd);
    return ok;
}

static int rfkill_switch_add(struct rfkill_event *event)
{
    char sysname[PATH_MAX];
    struct rfkill_switch *s = NULL;
    int fd_name = -1;
    int r = -1;
    int type;

    DEBUG("");

    /* reading switch metadata could fail if switch is already removed
       when we get here */

    /* get the name to check the bt chip */
    snprintf(sysname, sizeof(sysname), "/sys/class/rfkill/rfkill%u/name",
	     event->idx);

    fd_name = open(sysname, O_RDONLY);
    if (fd_name < 0) {
	WARN("Failed to open rfkill name (%s/%d)", strerror(errno), errno);
	goto out;
    }

    /* read name */
    memset(sysname, 0, sizeof(sysname));
    if (read(fd_name, sysname, sizeof(sysname) - 1) < 0) {
	WARN("Failed to read rfkill name (%s/%d)", strerror(errno), errno);
	goto out;
    }

    /* based on chip read its config file, if any, and define the hciattach utility used to dowload the patch */
    if (!strncmp(BCM_RFKILL_NAME, sysname, sizeof(BCM_RFKILL_NAME))) {
	read_config(config_file);
	snprintf(hciattach, sizeof(hciattach), patcher_impl[main_opts.patcher].name);
	type = BT_PWR;
    } else if (g_str_has_prefix(sysname, "hci")) {
	type = BT_HCI;
    } else {
	DEBUG("Skipping over unsupported rfkill switch '%s'", sysname);
	goto out;
    }

    DEBUG("Recording rfkill switch %d into hash", event->idx);
    s = g_new0(struct rfkill_switch, 1);
    s->name = g_strdup(sysname);
    s->type = type;
    if (type == BT_HCI) {
	s->hci.dev_id = atoi(sysname + 3);
    }
    g_hash_table_replace(switch_hash, GINT_TO_POINTER(event->idx), s);

    r = 0;

out:
    if (fd_name >= 0)
	close(fd_name);

    return r;
}

int main(int argc, char **argv)
{
    struct rfkill_event event;
    struct pollfd p;
    ssize_t len;
    int fd, n;
    struct rfkill_switch *s = NULL;

    switch_hash = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
					switch_free);

    opterr = 0;
    while (1) {
        static struct option opts[] = {
            { "btmodule", required_argument, NULL, 'b' },
            { "config", required_argument, NULL, 'c' },
            { "debug", no_argument, NULL, 'd' },
            { "stderr", no_argument, NULL, 's' },
            { 0, 0, 0, 0 }
        };
        int c;

        c = getopt_long(argc, argv, ":b:c:ds", opts, NULL);
        if (c == -1)
            break;

        switch (c) {
        case 'b':
            /* Not in config file because config file isn't loaded
               until BT rfkill switch is identified */
            bt_module = optarg;
            break;
        case 'c':
            config_file = optarg;
            break;
        case 'd':
            log_debug = 1;
            break;
        case 's':
            log_stderr = 1;
            break;
        case ':':
            FATAL("Option '%s' missing argument", argv[optind-1]);
        default:
            FATAL("Unknown option '%s'", argv[optind-1]);
        }
    }

    INFO("Starting bluetooth_rfkill_event");

    random_default_bdaddr();
    DEBUG("Default bdaddr: %s", default_bd_addr);

    /* If Bluetooth kernel module is specified, try to unload and
       reload it before starting up. */
    if (bt_module) {
        char buf[PATH_MAX];
        int r;

        INFO("Reloading Bluetooth module %s", bt_module);

        snprintf(buf, sizeof(buf), "/sbin/modprobe -r %s", bt_module);
        r = system_timeout(buf);
        if (!WIFEXITED(r) || WEXITSTATUS(r)) {
            /* May fail if module isn't there at the moment, that's fine */
            INFO("Failed to unload Bluetooth module %s (ignoring)", bt_module);
        } else {
            INFO("Unloaded Bluetooth module %s", bt_module);
        }

        snprintf(buf, sizeof(buf), "/sbin/modprobe %s", bt_module);
        r = system_timeout(buf);
        if (!WIFEXITED(r) || WEXITSTATUS(r)) {
            FATAL("Failed to load Bluetooth module %s", bt_module);
        }
        INFO("Loading Bluetooth module %s succeeded", bt_module);
    }

    /* this code is ispired by rfkill source code */

    fd = open("/dev/rfkill", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        FATAL("Can't open RFKILL control device (%s/%d)",
              strerror(errno), errno);
    }

    memset(&p, 0, sizeof(p));
    p.fd = fd;
    p.events = POLLIN | POLLHUP;

    while (1) {
        reap_exited_children();
        n = poll(&p, 1, 1000);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            FATAL("Failed to poll RFKILL control device (%s/%d)",
                  strerror(errno), errno);
            break;
        }

        if (n == 0)
            continue;

        len = read(fd, &event, sizeof(event));
        if (len < 0) {
            FATAL("Reading of RFKILL events failed (%s/%d)",
                  strerror(errno), errno);
            break;
        }

        if (len != sizeof(event)) {
            FATAL("Wrong size of RFKILL event (%s/%d)",
                  strerror(errno), errno);
            break;
        }

        /* ignore event for others interfaces (not bluetooth) */
        if (event.type != RFKILL_TYPE_BLUETOOTH)
            continue;

        DEBUG("rfkill event: idx %u type %s(%u) op %s(%u) soft %u hard %u",
              event.idx, type2string(event.type), event.type,
              op2string(event.op), event.op, event.soft, event.hard);

        /* Read rfkill switch metadata on addition; no need to read it
	   repeatedly on every change. */
        if (event.op == RFKILL_OP_ADD)
	    if (rfkill_switch_add(&event) < 0)
		continue;

	s = g_hash_table_lookup(switch_hash, GINT_TO_POINTER(event.idx));
	if (!s) {
	    WARN("Unknown rfkill switch %d", event.idx);
	    continue;
	}

        switch (event.op) {
        case RFKILL_OP_ADD:
        case RFKILL_OP_CHANGE:
        case RFKILL_OP_CHANGE_ALL:

            if (s->type == BT_PWR) {

                if (event.soft || event.hard) {
                    INFO("BT power driver blocked");

                    free_hci();
                    hci_dev_registered = FALSE;

                    if (!wait_hci_state(FALSE))
                        WARN("HCI device still registered after detach");

                    INFO("BT disabled; daemon remains running");
                    break;
                }

                INFO("BT power driver unblocked");

                if (is_patcher_up()) {
                    if (!main_opts.enable_hci || hci_present()) {
                        hci_dev_registered = main_opts.enable_hci;
                        INFO("Patcher already running");
                        break;
                    }

                    WARN("Stale patcher process without HCI");
                    free_hci();
                }

                hci_dev_registered = FALSE;

                if (is_patcher_up() || !wait_hci_state(FALSE)) {
                    ERROR("Previous Bluetooth attachment still active");
                    rfkill_set_index(event.idx, TRUE);
                    break;
                }

                /* Allow the controller to settle before initialization. */
                sleep(3);

                if (!attach_hci()) {
                    ERROR("BT initialization failed; cleaning up");

                    free_hci();
                    hci_dev_registered = FALSE;

                    if (!wait_hci_state(FALSE))
                        WARN("HCI device remains after failed attachment");

                    /* Return to OFF, rather than endlessly restarting. */
                    rfkill_set_index(event.idx, TRUE);

                    INFO("Waiting for next Bluetooth activation");
                    break;
                }

                INFO("Patcher started");
                INFO("BT enabled");

            } else if (s->type == BT_HCI && hci_dev_registered) {

                if (!event.soft && !event.hard) {
                    INFO("HCI unblocked");

                    if (main_opts.up_hci)
                        up_hci(s->hci.dev_id);

                } else if (event.op == RFKILL_OP_ADD &&
                           event.soft && !event.hard) {

                    /* Unblock only the newly registered HCI interface. */
                    INFO("Unblocking new HCI rfkill index %u", event.idx);
                    rfkill_set_index(event.idx, FALSE);

                } else {
                    INFO("HCI blocked");
                }
            }

            break;

        case RFKILL_OP_DEL:

            if (s->type == BT_PWR) {
                free_hci();
                hci_dev_registered = FALSE;
            } else if (s->type == BT_HCI && !hci_present()) {
                hci_dev_registered = FALSE;
            }

            DEBUG("Removing rfkill switch %d from hash", event.idx);
            g_hash_table_remove(switch_hash,
                                GINT_TO_POINTER(event.idx));
            break;

        default:
            continue;
        }

    }

    close(fd);

    return 0;
}
