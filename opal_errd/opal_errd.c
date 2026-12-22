/**
 * @file	opal_errd.c
 * @brief	Daemon to read/parse OPAL error/events
 *
 * Copyright (C) 2014-2019 IBM Corporation
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 */

/*
 * This file supports
 *   1. Reading OPAL platform logs from sysfs
 *   2. Writing OPAL platform logs to individual files under /var/log/opal-elog
 *   3. ACK platform log
 *   4. Parsing required fields from log and write to syslog
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
#include <unistd.h>
#include <string.h>
#include <fcntl.h>
#include <errno.h>
#include <syslog.h>
#include <signal.h>
#include <sys/stat.h>
#include <limits.h>
#include <poll.h>
#include <dirent.h>
#include <libgen.h>
#include <sys/inotify.h>
#include <assert.h>
#include <endian.h>
#include <inttypes.h>
#include <time.h>
#include <libudev.h>
#include <sys/wait.h>

#include "opal-elog-parse/opal-elog.h"
#include "opal-elog-parse/opal-event-data.h"
#include "opal-elog-parse/opal-esel-parse.h"

#define INOTIFY_FD	0
#define UDEV_FD		1
#define POLL_TIMEOUT	1000 /* In milliseconds */

#define DEFAULT_SYSFS_PATH		"/sys"
#define DEFAULT_DUMP_PATH		"firmware/opal/dump"
#define DEFAULT_OUTPUT_DIR		"/var/log/opal-elog"
#define DEFAULT_EXTRACT_DUMP_CMD	"/usr/sbin/extract_opal_dump"
#define DEFAULT_EXTRACT_DUMP_FNAME "extract_opal_dump"

/**
 * Length of elog ID string (including the null)
 * eg: 0x12345678
 */
#define ELOG_STR_SIZE	11
/**
 * ELOG retention policy
 */
#define DEFAULT_MAX_ELOGS		1000

volatile int terminate;

enum {
	OPAL_ELOG_INVALID = -1,
	OPAL_ELOG_INFORMATIONAL,
	OPAL_ELOG_SERVICEABLE
};

/* NB: All suffixes to be of same length */
#define ELOG_FILE_SUFFIX_SRVC		"srvc"
#define ELOG_FILE_SUFFIX_INFO		"info"
#define ELOG_FILE_SUFFIX_INVALID	"invl"

#define ELOG_TYPE_STR(etype) \
        ((etype) == OPAL_ELOG_SERVICEABLE) ? \
               ELOG_FILE_SUFFIX_SRVC : ELOG_FILE_SUFFIX_INFO

static bool rotate_info_logs = false;
static bool rotate_srvc_logs = false;

/* Safe to ignore sig, this only gets called on SIGTERM */
static void term_handler(int sig)
{
	terminate = 1;
}

/* may move this into header to avoid code duplication */
static bool is_regular_file(const struct dirent *d)
{
	struct stat sbuf;

	if (d->d_type == DT_DIR)
		return 0;
	if (d->d_type == DT_REG)
		return 1;
	if (stat(d->d_name,&sbuf))
		return 0;
	if (S_ISDIR(sbuf.st_mode))
		return 0;
	if (d->d_type == DT_UNKNOWN)
		return 1;

	return 0;
}

/* Your job to free the return value */
static char *find_opal_errd_dir(void)
{
	struct stat sb;
	ssize_t r;
	char *errd_path;
	char *path_end;
	if (lstat("/proc/self/exe", &sb) == -1) {
		syslog(LOG_WARNING, "lstat(/proc/self/exe) failed (%d:%s)\n",
		       errno, strerror(errno));
		return NULL;
	}

	errd_path = malloc(sb.st_size + 1);
	if (!errd_path) {
		syslog(LOG_ERR, "Failed to allocate memory for executable path\n");
		return NULL;
	}

	r = readlink("/proc/self/exe", errd_path, sb.st_size);
	if (r <= 0 || r > sb.st_size) {
		syslog(LOG_WARNING, "readlink(/proc/self/exe) failed (%d:%s)\n",
		       errno, strerror(errno));
		goto out;
	}

	/* Just interested in the path, trim fname  */
	path_end = strrchr(errd_path, '/');
	if (path_end == NULL) {
		syslog(LOG_WARNING, "Could not determine directory from executable path\n");
		goto out;
	}

	/* + 1 to ensure the trailing / stays in */
	*(path_end + 1) = '\0';
	return errd_path;

out:
	free(errd_path);
	return NULL;
}

/* Your job to free the returned path */
static int find_extract_opal_dump_cmd(char **r_dump_path)
{
	char *errd_path;
	char *dump_path;
	*r_dump_path = NULL;
	/* Check default location */
	if (access(DEFAULT_EXTRACT_DUMP_CMD, X_OK) == 0) {
		syslog(LOG_DEBUG, "Found extract_opal_dump at default location: %s\n",
		       DEFAULT_EXTRACT_DUMP_CMD);
		*r_dump_path = strdup(DEFAULT_EXTRACT_DUMP_CMD);
		if (*r_dump_path == NULL) {
			syslog(LOG_ERR, "Failed to allocate memory for dump command path\n");
			return -1;
		}
		return 0;
	}

	syslog(LOG_DEBUG, "extract_opal_dump not found at default location %s,"
	       " searching executable directory\n", DEFAULT_EXTRACT_DUMP_CMD);

	errd_path = find_opal_errd_dir();
	if (!errd_path) {
		syslog(LOG_WARNING, "Could not determine opal_errd executable directory\n");
		return -1;
	}

	/* Look in where ever errd was executed from */
	dump_path = malloc(strlen(errd_path) + strlen(DEFAULT_EXTRACT_DUMP_FNAME) + 1);
	if (!dump_path) {
		syslog(LOG_ERR, "Failed to allocate memory for dump command path\n");
		free(errd_path);
		return -1;
	}

	strcpy(dump_path, errd_path);
	strcat(dump_path, DEFAULT_EXTRACT_DUMP_FNAME);
	free(errd_path);
	if (access(dump_path, X_OK) == 0) {
		syslog(LOG_DEBUG, "Found extract_opal_dump at: %s\n", dump_path);
		*r_dump_path = dump_path;
		return 0;
	}

	syslog(LOG_WARNING, "extract_opal_dump not found at %s\n", dump_path);
	free(dump_path);
	return -1;
}

/*
 * The filetype is determined by the filename format.
 * The format is <timestamp>-<logid>-<elog_type>
 *	- The timestamp was earlier used for determining how old the log is,
 *	  and is no longer used by the purging logic, retained for backward
 *	  compatibility reasons.
 *	- logid of the particular error log.
 *	- elog_type = (srvc|info)
 *		- srvc : indicates the error log is serviceable log.
 *		- info : indicates the error log is an informational log.
 */
static int get_elog_filetype(const char *name)
{
	int ret = OPAL_ELOG_INVALID;
	int name_len= strlen(name);
	int suffix_len = strlen(ELOG_FILE_SUFFIX_SRVC);
	int file_type_offset = name_len -  suffix_len;

	if (name_len < suffix_len)
		return ret;

	if (!strcmp(name + file_type_offset, ELOG_FILE_SUFFIX_SRVC))
		ret = OPAL_ELOG_SERVICEABLE;
	else if (!strcmp(name + file_type_offset, ELOG_FILE_SUFFIX_INFO))
		ret = OPAL_ELOG_INFORMATIONAL;

	return ret;
}

static int is_serviceable_elog_file(const struct dirent *d)
{
	if (is_regular_file(d) &&
	    (get_elog_filetype(d->d_name) == OPAL_ELOG_SERVICEABLE))
		return 1;

	return 0;
}

static int is_informational_elog_file(const struct dirent *d)
{
	if (is_regular_file(d) &&
	    (get_elog_filetype(d->d_name) == OPAL_ELOG_INFORMATIONAL))
		return 1;

	return 0;
}

static int is_suffixless_elog_filename(const struct dirent *d)
{
	if (strstr(d->d_name, "-0x") && is_regular_file(d) &&
	    (get_elog_filetype(d->d_name) == OPAL_ELOG_INVALID))
		return 1;

	return 0;
}

static int get_elog_type_from_file_data(char *path)
{
	struct stat sbuf;
	struct esel_header eselhdr;
	void *buf = &eselhdr;
	uint16_t action;
	int elog_type = OPAL_ELOG_INVALID;
	int fd = -1;
	size_t bufsz, readsz;
	off_t seek_loc;

	if (stat(path, &sbuf) == -1) {
		syslog(LOG_WARNING, "stat(%s) failed (%d:%s)\n",
		       path, errno, strerror(errno));
		return elog_type;
	}

	bufsz = sbuf.st_size;
	if (bufsz > OPAL_ERROR_LOG_MAX) {
		syslog(LOG_WARNING, "Elog file %s size (%zu) exceeds maximum,"
		       " skipping type detection\n", path, bufsz);
		return elog_type;
	}

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		syslog(LOG_ERR, "Failed to open elog file %s (%d:%s)\n",
		       path, errno, strerror(errno));
		return elog_type;
	}

	readsz = read(fd, &eselhdr, sizeof(eselhdr));
	if (readsz < sizeof(eselhdr)) {
		syslog(LOG_WARNING, "Short read on elog file %s"
		       " (expected %zu, got %zu)\n",
		       path, sizeof(eselhdr), readsz);
		goto out;
	}

	seek_loc = ELOG_ACTION_OFFSET;
	if(is_esel_header(buf))
		seek_loc += sizeof(eselhdr);

	if(lseek(fd, seek_loc, SEEK_SET) < 0)
		goto out;

	readsz = read(fd, &action, sizeof(uint16_t));
	if ((be16toh(action) & ELOG_ACTION_FLAG_SERVICE) ||
	    (be16toh(action) & ELOG_ACTION_FLAG_CALL_HOME))
		elog_type = OPAL_ELOG_SERVICEABLE;
	else
		elog_type = OPAL_ELOG_INFORMATIONAL;

out:
	if (fd != -1)
		close(fd);

	return elog_type;
}

/*
 * The pruning logic depends on the file name formatting to determine the log
 * type before considering them for pruning. The old log files which are in
 * the naming format of <timestamp>-<logid> are renamed here to
 * <timestamp>-<logid>-<elog_type>.
 */
static void rename_old_logs(const char *output_dir)
{
	int n;
	int dir_fd = -1;
	size_t i;
	char oldname[PATH_MAX];
	char newname[PATH_MAX];
	int elog_type;
	char *out_dir = NULL;
	struct dirent **namelist;
	struct dirent *dirent;
	int rc;

	n = scandir(output_dir, &namelist, is_suffixless_elog_filename, alphasort);
	if (n < 0) {
		syslog(LOG_WARNING, "Failed to scan directory for old logs: %s (%d:%s)\n",
		       output_dir, errno, strerror(errno));
		return;
	}
	syslog(LOG_DEBUG, "Found %d old-format elog file(s) to rename in %s\n",
	       n, output_dir);

	for (i = 0; i < n; i++) {
		dirent = namelist[i];
		if (dirent->d_name[0] == '.') {
			free(namelist[i]);
			continue;
		}

		rc = snprintf(oldname, sizeof(oldname), "%s/%s",
				output_dir, dirent->d_name);
		if (rc < 0 || rc >= sizeof(oldname)) {
			syslog(LOG_ERR, "%s:%d - Unable to format %s\n",
					__func__, __LINE__, dirent->d_name);
			free(namelist[i]);
			continue;
		}

		elog_type = get_elog_type_from_file_data(oldname);
		if (elog_type == OPAL_ELOG_INVALID) {
			syslog(LOG_WARNING, "Could not determine elog type for %s,"
			       " skipping rename\n", oldname);
			free(namelist[i]);
			continue; /* Delete the file here ? */
		}

		rc = snprintf(newname, sizeof(newname), "%s-%s",
				oldname, ELOG_TYPE_STR(elog_type));
		if (rc < 0 || rc >= sizeof(newname)) {
			syslog(LOG_ERR, "%s:%d - Unable to format %s\n",
					__func__, __LINE__, ELOG_TYPE_STR(elog_type));
			free(namelist[i]);
			continue;
		}

		if (rename(oldname, newname) < 0) {
			syslog(LOG_WARNING, "Couldn't rename logfile %s to "
			       "%s : %s\n", oldname, newname, strerror(errno));
		}
		free(namelist[i]);
	}
	free(namelist);

	out_dir = strdup(output_dir);
	if (!out_dir)
		return;

	dir_fd = open(dirname(out_dir), O_RDONLY|O_DIRECTORY);
	if (dir_fd == -1) {
		syslog(LOG_NOTICE, "Failed to open platform elog directory: %s"
		       " (%d:%s)\n", out_dir, errno, strerror(errno));
	} else {
		if (fsync(dir_fd) == -1)
			syslog(LOG_NOTICE, "Failed to sync platform elog "
			       "directory: %s (%d:%s)\n",
			       out_dir, errno, strerror(errno));
		close(dir_fd);
	}

	free(out_dir);
}

static void rotate_logs(const char *elog_dir, int max_logs, int elog_type)
{
	int i;
	int nfiles;
	int ret = 0;
	int trim = 1;
	struct dirent **filelist;
	int (* filter)(const struct dirent *);

	if (elog_type == OPAL_ELOG_SERVICEABLE)
		filter = &is_serviceable_elog_file;
	else
		filter = &is_informational_elog_file;

	/* Retrieve file list */
	if (chdir(elog_dir) < 0) {
		syslog(LOG_ERR, "chdir(%s) failed (%d:%s)\n",
		       elog_dir, errno, strerror(errno));
		return;
	}

	nfiles = scandir(elog_dir, &filelist, filter, alphasort);
	if (nfiles < 0) {
		syslog(LOG_ERR, "Error scanning the log directory %s (%d:%s)\n",
		       elog_dir, errno, strerror(errno));
		return;
	}

	syslog(LOG_DEBUG, "Rotating %s logs: %d files found, max_logs=%d\n",
	       (elog_type == OPAL_ELOG_SERVICEABLE) ? "serviceable" : "informational",
	       nfiles, max_logs);

	for (i = 0; i < nfiles; i++) {
		if (!trim){
			free(filelist[i]);
			continue;
		}

		/* Names are ordered 'oldest first' from scandir */
		if (i >= (nfiles - max_logs))
			trim = 0;

		if (trim) {
			syslog(LOG_INFO, "Rotating out old elog: %s\n",
			       filelist[i]->d_name);
			ret = remove(filelist[i]->d_name);
			if (ret)
				syslog(LOG_ERR, "Error removing %s (%d:%s)\n",
				       filelist[i]->d_name, errno, strerror(errno));
		}
		free(filelist[i]);
	}
	free(filelist);

	return;
}

/* Parse required fields from error log */
static int parse_log(char *buffer, size_t bufsz, int *elog_type)
{
	uint32_t logid;
	char src[ELOG_SRC_SIZE+1];
	uint8_t severity;
	uint8_t subsysid;
	uint16_t action;
	const char *parse;
	char *parse_action = "NONE";
	const char *failingsubsys = "Not Applicable";

	if (bufsz < ELOG_MIN_READ_OFFSET) {
		syslog(LOG_NOTICE, "Insufficient data, cannot parse elog.\n");
		return -1;
	}

	logid = be32toh(*(uint32_t*)(buffer + ELOG_ID_OFFSET));

	memcpy(src, (buffer + ELOG_SRC_OFFSET), ELOG_SRC_SIZE);
	src[ELOG_SRC_SIZE] = '\0';

	subsysid = buffer[ELOG_SUBSYSTEM_OFFSET];
	severity = buffer[ELOG_SEVERITY_OFFSET];

	/* Every category has a generic entry at 0x?0 */
	parse = get_severity_desc(severity & 0xF0);

	action = be16toh(*(uint16_t *)(buffer + ELOG_ACTION_OFFSET));
	if ((action & ELOG_ACTION_FLAG_SERVICE) &&
	    (action & ELOG_ACTION_FLAG_CALL_HOME))
		parse_action = "Service action and call home required";
	else if ((action & ELOG_ACTION_FLAG_SERVICE))
		parse_action = "Service action required";
	else
		parse_action = "No service action required";

	/* Every category has a generic entry at 0x?0 */
	failingsubsys = get_subsystem_name(subsysid  & 0xF0);

	syslog(LOG_NOTICE, "LID[%x]::SRC[%s]::%s::%s::%s\n",
	       logid, src, failingsubsys, parse, parse_action);

	if ((action & ELOG_ACTION_FLAG_SERVICE) &&
	    !(action & ELOG_ACTION_FLAG_CALL_HOME))
		syslog(LOG_NOTICE, "Run \'opal-elog-parse -d 0x%x\' "
		       "for the details.\n", logid);

	if ((action & ELOG_ACTION_FLAG_SERVICE) ||
	    (action & ELOG_ACTION_FLAG_CALL_HOME)) {
		*elog_type = OPAL_ELOG_SERVICEABLE;
		rotate_srvc_logs = true;
	} else {
		*elog_type = OPAL_ELOG_INFORMATIONAL;
		rotate_info_logs = true;
	}

	return 0;
}

/**
 * Check platform dump
 */
static void check_platform_dump(const char *extract_opal_dump_cmd,
		const char *sysfs_path, const char *max_dump)
{
	int status;
	pid_t fork_pid;

	if (!extract_opal_dump_cmd || !sysfs_path)
		return;

	if (access(extract_opal_dump_cmd, X_OK) != 0) {
		syslog(LOG_NOTICE, "The command \"%s\" is not executable.\n",
				extract_opal_dump_cmd);
		return;
	}

	fork_pid = fork();
	if (fork_pid == -1) {
		syslog(LOG_NOTICE, "Couldn't fork() (%d:%s)\n",
		       errno, strerror(errno));
		return;
	} else if (fork_pid == 0) {
		/* Child */
		char *args[] = { (char *)extract_opal_dump_cmd, "-s", (char *)sysfs_path,
			/* space for -m */(char *) NULL, /* space for max_dump */(char *) NULL,
			(char *) NULL
		};
		char *envs[] = { NULL };
		if (max_dump) {
			args[3] = "-m";
			args[4] = (char *)max_dump;
		}
		execve(extract_opal_dump_cmd, args, envs);
		syslog(LOG_ERR, "Couldn't execv() into: %s (%d:%s)\n",
		       extract_opal_dump_cmd, errno, strerror(errno));
		exit(EXIT_FAILURE);
	}

	/* Parent - wait for child process to complete */
	if (waitpid(fork_pid, &status, 0) == -1) {
		syslog(LOG_ERR, "Wait failed, while running %s command\n",
		       extract_opal_dump_cmd);
		return;
	}

	status = (int8_t)WEXITSTATUS(status);
	if (status) {
		syslog(LOG_ERR, "%s command execution failed\n",
		       extract_opal_dump_cmd);
		return;
	}
}

static int ack_elog(const char *elog_path)
{
	char ack_file[PATH_MAX];
	int fd;
	int rc;

	rc = snprintf(ack_file, sizeof(ack_file), "%s/acknowledge", elog_path);
	if (rc >= PATH_MAX) {
		syslog(LOG_ERR, "Path to elog ack file is too big\n");
		return -1;
	}

	fd = open(ack_file, O_WRONLY);

	if (fd == -1) {
		syslog(LOG_ERR, "Failed to acknowledge elog: %s"
		       " (%d:%s)\n",
		       ack_file, errno, strerror(errno));
		return -1;
	}

	rc = write(fd, "ack\n", 4);
	if (rc != 4) {
		syslog(LOG_ERR, "Failed to acknowledge elog: %s"
		       " (%d:%s)\n",
		       ack_file, errno, strerror(errno));
		close(fd);
		return -1;
	}

	close(fd);

	return 0;
}

static int process_elog(const char *elog_path, const char *output)
{
	int in_fd = -1;
	int out_fd = -1;
	int dir_fd = -1;
	char elog_raw_path[PATH_MAX];
	char *name;
	size_t bufsz;
	struct stat sbuf;
	int ret = -1;
	ssize_t sz = 0;
	ssize_t readsz = 0;
	int rc;
	char *output_dir = NULL;
	char *buf = NULL;
	char output_file[PATH_MAX];
	int elog_type;

	rc = snprintf(elog_raw_path, sizeof(elog_raw_path),
		      "%s/raw", elog_path);
	if (rc >= PATH_MAX) {
		syslog(LOG_ERR, "Path to elog file is too big\n");
		goto err;
	}

	if (stat(elog_raw_path, &sbuf) == -1)
		goto err;

	bufsz = sbuf.st_size;
	buf = malloc(bufsz);
	if (!buf) {
		syslog(LOG_ERR, "Failed to allocate memory\n");
		goto err;
	}

	in_fd = open(elog_raw_path, O_RDONLY);
	if (in_fd == -1) {
		syslog(LOG_ERR, "Failed to open elog: %s (%d:%s)\n",
		       elog_raw_path, errno, strerror(errno));
		goto err;
	}

	do {
		readsz = read(in_fd, buf+sz, bufsz-sz);
		if (readsz == -1) {
			syslog(LOG_ERR, "Failed to read elog: %s (%d:%s)\n",
			       elog_raw_path, errno, strerror(errno));
			goto err;
		}

		/* Unexpected EOF would cause an infinite loop because sz would
		 * never reach bufsz.
		 */
		if (readsz == 0) {
			syslog(LOG_ERR, "Unexpected EOF while reading elog: %s\n",
			       elog_raw_path);
			goto err;
		}

		sz += readsz;
	} while(sz != bufsz);

	if (parse_log(buf, bufsz, &elog_type)) {
		goto err;
	}

	/* Parse elog filename */
	name = basename(dirname(elog_raw_path));

	/* Suffix the elog type, used by purging logic */
	rc = snprintf(output_file, sizeof(output_file), "%s/%d-%s-%s",
		      output, (int)time(NULL), name, ELOG_TYPE_STR(elog_type));
	if (rc >= PATH_MAX) {
		syslog(LOG_ERR, "Path to elog output file is too big\n");
		goto err;
	}

	out_fd = open(output_file, O_WRONLY  | O_CREAT,
			S_IRUSR | S_IWUSR | S_IRGRP);

	if (out_fd == -1) {
		syslog(LOG_ERR, "Failed to create elog output file: %s (%d:%s)\n",
		       output_file, errno, strerror(errno));
		goto err;
	}

	sz = write(out_fd, buf, bufsz);
	if (sz != bufsz) {
		syslog(LOG_ERR, "Failed to write elog output file: %s (%d:%s)\n",
		       output_file, errno, strerror(errno));
		goto err;
	}

	rc = fsync(out_fd);
	if (rc == -1) {
		syslog(LOG_ERR, "Failed to sync elog output file: %s (%d:%s)\n",
		       output_file, errno, strerror(errno));
		goto err;
	}

	output_dir = strdup(output);
	if (!output_dir)
		goto err;

	dir_fd = open(dirname(output_dir), O_RDONLY|O_DIRECTORY);
	if (dir_fd == -1) {
		syslog(LOG_ERR, "Failed to open platform elog directory: %s"
		       " (%d:%s)\n", output_dir, errno, strerror(errno));
	} else {
		rc = fsync(dir_fd);
		if (rc == -1)
			syslog(LOG_ERR, "Failed to sync platform elog "
			       "directory: %s (%d:%s)\n",
			       output_dir, errno, strerror(errno));
	}

	ret = 0;
err:
	if (in_fd != -1)
		close(in_fd);
	if (out_fd != -1)
		close(out_fd);
	if (dir_fd != -1)
		close(dir_fd);
	free(output_dir);
	free(buf);
	return ret;
}

/* Read logs from opal sysfs interface */
static int find_and_read_elog_events(const char *elog_dir, const char *output_path)
{
	int rc = 0;
	struct dirent **namelist;
	struct dirent *dirent;
	char elog_path[PATH_MAX];
	int is_dir = 0;
	struct stat sbuf;
	int retval = 0;
	int n;
	int i;

	n = scandir(elog_dir, &namelist, NULL, alphasort);
	if (n < 0) {
		syslog(LOG_ERR, "Failed to scan elog directory %s (%d:%s)\n",
		       elog_dir, errno, strerror(errno));
		return -1;
	}
	syslog(LOG_DEBUG, "Scanning elog directory %s: %d entries found\n",
	       elog_dir, n);

	for (i = 0; i < n; i++) {
		dirent = namelist[i];

		if (dirent->d_name[0] == '.') {
			free(namelist[i]);
			continue;
		}

		rc = snprintf(elog_path, sizeof(elog_path), "%s/%s",
				elog_dir, dirent->d_name);
		if (rc < 0 || rc >= sizeof(elog_path)) {
			syslog(LOG_ERR, "%s:%d - Unable to format %s\n",
					__func__, __LINE__, dirent->d_name);
			free(namelist[i]);
			continue;
		}

		is_dir = 0;

		if (dirent->d_type == DT_DIR) {
			is_dir = 1;
		} else {
			/* Fall back to stat() */
			rc = stat(elog_path, &sbuf);
			if (rc == -1) {
				syslog(LOG_WARNING, "stat(%s) failed (%d:%s), skipping\n",
				       elog_path, errno, strerror(errno));
				free(namelist[i]);
				continue;
			}

			if (S_ISDIR(sbuf.st_mode)) {
				is_dir = 1;
			}
		}

		if (is_dir) {
			syslog(LOG_DEBUG, "Processing elog directory: %s\n", elog_path);
			rc = process_elog(elog_path, output_path);
			if (rc != 0 && retval == 0)
				retval = -1;
			if (rc == 0 && retval >= 0)
				retval++;
			ack_elog(elog_path);
		}

		free(namelist[i]);
	}

	free(namelist);

	return retval;
}

static char *validate_extract_opal_dump(const char *cmd)
{
	char *extract_opal_dump_cmd = NULL;
	/* User didn't specify an extract_opal_dump command */
	if (!cmd) {
		if (find_extract_opal_dump_cmd(&extract_opal_dump_cmd) != 0)
			syslog(LOG_WARNING, "Could not find an opal dump extractor tool\n");
	} else {
		if (access(cmd, X_OK) == 0) {
			extract_opal_dump_cmd = strdup(cmd);
			if (!extract_opal_dump_cmd)
				syslog(LOG_ERR, "Memory allocation error, extract_opal_dump "
						"will not be called\n");
		} else {
			syslog(LOG_WARNING, "Couldn't execute extract_opal_dump "
					"command: %s (%d, %s), dumps will not be extracted\n",
					cmd, errno, strerror(errno));
		}
	}

	return extract_opal_dump_cmd;
}

static int opal_init_udev(struct udev **r_udev,
			  struct udev_monitor **r_udev_mon, int *r_fd)
{
	struct udev *udev = NULL;
	struct udev_monitor *udev_mon = NULL;
	int fd = -1;
	int rc = -1;

	udev = udev_new();
	if (!udev) {
		syslog(LOG_ERR, "Error creating udev object");
		goto init_udev_exit;
	}

	udev_mon = udev_monitor_new_from_netlink(udev, "udev");
	if (!udev_mon) {
		syslog(LOG_ERR, "Error creating udev monitor object");
		goto init_udev_exit;
	}

	rc = udev_monitor_filter_add_match_subsystem_devtype(udev_mon, "dump", NULL);
	if (rc < 0) {
		syslog(LOG_ERR, "Error (%d) adding udev match to dump", rc);
		goto init_udev_exit;
	}

	rc = udev_monitor_filter_add_match_subsystem_devtype(udev_mon, "elog", NULL);
	if (rc < 0) {
		syslog(LOG_ERR, "Error (%d) adding udev match to elog", rc);
		goto init_udev_exit;
	}

	rc = udev_monitor_enable_receiving(udev_mon);
	if (rc < 0) {
		syslog(LOG_ERR, "Error (%d) enabling receiving on udev", rc);
		goto init_udev_exit;
	}

	fd = udev_monitor_get_fd(udev_mon);

init_udev_exit:
	if (rc != 0) {
		if (udev_mon)
			udev_monitor_unref(udev_mon);
		if (udev)
			udev_unref(udev);
		udev = NULL;
		udev_mon = NULL;
	}
	*r_udev = udev;
	*r_udev_mon = udev_mon;
	*r_fd = fd;
	return rc;
}

static void help(const char* argv0)
{
	fprintf(stderr, "%s help:\n\n", argv0);
	fprintf(stderr, "-e cmd  - path to extract_opal_dump (default %s)\n",
		DEFAULT_EXTRACT_DUMP_CMD);
	fprintf(stderr, "-o dir  - output log entries to directory (default %s)\n",
		DEFAULT_OUTPUT_DIR);
	fprintf(stderr, "-s dir  - path to sysfs (default %s)\n",
		DEFAULT_SYSFS_PATH);
	fprintf(stderr, "-D      - don't daemonize, just run once.\n");
	fprintf(stderr, "-w      - watch for new events (default when daemon)\n");
	fprintf(stderr, "-m max  - maximum number of dumps of a specific type"
			" to be saved\n");
	fprintf(stderr, "-n max  - maximum number of elogs to keep (default %d)\n",
			DEFAULT_MAX_ELOGS);
	fprintf(stderr, "-c max  - maximum number of serviceable elogs to keep (default %d)\n",
			(int) 0.2 * DEFAULT_MAX_ELOGS);
	fprintf(stderr, "-a days - maximum age in days of elogs to keep. This option is deprecated\n");
	fprintf(stderr, "-h      - help (this message)\n");
}

int main(int argc, char *argv[])
{
	int rc = 0;
	int opt;
	char sysfs_path[PATH_MAX];
	char elog_path[PATH_MAX];
	char dump_path[PATH_MAX];
	char *extract_opal_dump_cmd = NULL;

	int log_options;

	struct udev *udev = NULL;
	struct udev_monitor *udev_mon = NULL;
	struct udev_device *udev_dev = NULL;
	struct pollfd fds[2];
	fds[INOTIFY_FD].fd = -1;
	char inotifybuf[sizeof(struct inotify_event) + NAME_MAX + 1];

	const char *devpath;
	char elog_str_name[ELOG_STR_SIZE];
	struct sigaction siga;

	int opt_daemon = 1;
	int opt_watch = 1;
	int opt_max_logs = DEFAULT_MAX_ELOGS;
	int max_info_logs = 0;
	int max_serviceable_logs = 0;
	int opt_max_age = 0; /* Deprecated, so doesnt matter */
	const char *opt_extract_opal_dump_cmd = NULL;
	const char *opt_max_dump = NULL;
	const char *opt_sysfs = DEFAULT_SYSFS_PATH;
	const char *opt_output_dir = DEFAULT_OUTPUT_DIR;

	while ((opt = getopt(argc, argv, "De:ho:s:m:wn:a:c:")) != -1) {
		switch (opt) {
		case 'D':
			opt_daemon = 0;
			opt_watch = 0;
			break;
		case 'w':
			opt_daemon = 0;
			opt_watch = 1;
			break;
		case 'o':
			opt_output_dir = optarg;
			break;
		case 'e':
			opt_extract_opal_dump_cmd = optarg;
			break;
		case 's':
			opt_sysfs = optarg;
			break;
		case 'm':
			opt_max_dump = optarg;
			break;
		case 'n':
			errno = 0;
			opt_max_logs = strtol(optarg,0,0);
			if(errno || opt_max_logs < 0){
				fprintf(stderr,"Invalid input for -n\n");
				exit(EXIT_FAILURE);
			}
			break;
		case 'c':
			errno = 0;
			max_serviceable_logs = strtol(optarg, 0, 0);
			if(errno || max_serviceable_logs < 0) {
				fprintf(stderr,"Invalid input for -c\n");
				exit(EXIT_FAILURE);
			}
			break;
		case 'a':
			errno = 0;
			opt_max_age = strtol(optarg,0,0);
			if(errno || opt_max_age < 0){
				fprintf(stderr,"Invalid input for -a\n");
				exit(EXIT_FAILURE);
			}
			break;
		case 'h':
			help(argv[0]);
			exit(EXIT_SUCCESS);
		default:
			help(argv[0]);
			exit(EXIT_FAILURE);
		}
	}

	/* syslog initialization */
	setlogmask(LOG_UPTO(LOG_DEBUG));
	log_options = LOG_CONS | LOG_PID | LOG_NDELAY;
	if (!opt_daemon)
		log_options |= LOG_PERROR;
	openlog("ELOG", log_options, LOG_LOCAL1);

	syslog(LOG_INFO, "Starting opal_errd: sysfs=%s output=%s max_elogs=%d\n",
	       opt_sysfs, opt_output_dir, opt_max_logs);

	/*
	 * By default 20% of the log counts are reserved for serviceable
	 * logs, if the user has not specified explicitly
	 */
	max_info_logs = opt_max_logs;
	if (!max_serviceable_logs) {
		max_serviceable_logs = 0.2 * opt_max_logs;
		max_info_logs = 0.8 * opt_max_logs;
	}
	syslog(LOG_DEBUG, "Log retention: max_info=%d max_serviceable=%d\n",
	       max_info_logs, max_serviceable_logs);

	/* Do we have a valid extract_opal_dump?
	 * Confirm that what the user entered is valid
	 * If not, try to locate a valid extract_opal_dump binary
	 */
	extract_opal_dump_cmd = validate_extract_opal_dump(opt_extract_opal_dump_cmd);
	if (extract_opal_dump_cmd)
		syslog(LOG_INFO, "Using extract_opal_dump command: %s\n",
		       extract_opal_dump_cmd);

	/* Validate dump sysfs path */
	snprintf(dump_path, sizeof(dump_path),
		 "%s/%s", opt_sysfs, DEFAULT_DUMP_PATH);
	if (access(dump_path, R_OK)) {
		syslog(LOG_WARNING, "Dump sysfs path not accessible: %s (%d: %s),"
		       " platform dump extraction disabled\n",
		       dump_path, errno, strerror(errno));
		free(extract_opal_dump_cmd);
		extract_opal_dump_cmd = NULL;
	} else {
		syslog(LOG_DEBUG, "Dump sysfs path: %s\n", dump_path);
	}

	/* Use PATH_MAX but admit that it may be insufficient */
	rc = snprintf(sysfs_path, sizeof(sysfs_path), "%s/firmware/opal",
		      opt_sysfs);
	if (rc >= PATH_MAX) {
		syslog(LOG_ERR, "sysfs_path for opal dir is too big\n");
		rc = EXIT_FAILURE;
		goto exit;
	}

	/* elog log path */
	rc = snprintf(elog_path, sizeof(elog_path), "%s/elog", sysfs_path);
	if (rc >= PATH_MAX) {
		syslog(LOG_ERR, "sysfs_path for elogs too big\n");
		rc = EXIT_FAILURE;
		goto exit;
	}

	rc = access(sysfs_path, R_OK);
	if (rc != 0) {
		syslog(LOG_ERR, "Error accessing sysfs: %s (%d: %s)\n",
		       sysfs_path, errno, strerror(errno));
		goto exit;
	}

	rc = access(opt_output_dir, W_OK);
	if (rc != 0) {
		if (errno == ENOENT) {
			rc = mkdir(opt_output_dir,
				   S_IRGRP | S_IRUSR | S_IWGRP | S_IWUSR | S_IXUSR);
			if (rc != 0) {
				syslog(LOG_ERR, "Error creating output directory:"
						" %s (%d: %s)\n", opt_output_dir, errno,
						strerror(errno));
				goto exit;
			}
		} else {
			syslog(LOG_ERR, "Error accessing directory: %s (%d: %s)\n",
					opt_output_dir, errno, strerror(errno));
			goto exit;
		}
	}

	fds[INOTIFY_FD].fd = inotify_init();
	if (fds[INOTIFY_FD].fd == -1) {
		syslog(LOG_ERR, "Error setting up inotify (%d:%s)\n",
		       errno, strerror(errno));
		rc = EXIT_FAILURE;
		goto exit;
	}

	rc = inotify_add_watch(fds[INOTIFY_FD].fd, sysfs_path, IN_CREATE);
	if (rc == -1) {
		syslog(LOG_ERR, "Error adding inotify watch for %s (%d: %s)\n",
		       sysfs_path, errno, strerror(errno));
		goto exit;
	}

	rc = opal_init_udev(&udev, &udev_mon, &(fds[UDEV_FD].fd));
	if (rc != 0)
		goto exit;
	syslog(LOG_DEBUG, "udev monitor initialised (fd=%d)\n", fds[UDEV_FD].fd);

	/* Convert the opal_errd process to a daemon. */
	if (opt_daemon) {
		syslog(LOG_DEBUG, "Daemonizing opal_errd\n");
		rc = daemon(0, 0);
		if (rc) {
			syslog(LOG_ERR, "Cannot daemonize opal_errd, "
			       "opal_errd cannot continue.\n");
			goto exit;
		}
		syslog(LOG_INFO, "opal_errd running as daemon\n");

		siga.sa_handler = SIG_IGN;
		sigemptyset(&siga.sa_mask);
		siga.sa_flags = 0;
		sigaction(SIGHUP, &siga, NULL);

		/* Setup a signal handler for SIGTERM */
		siga.sa_handler = &term_handler;
		rc = sigaction(SIGTERM, &siga, NULL);
		if (rc) {
			syslog(LOG_NOTICE, "Could not initialize signal handler"
			       " for termination signal (SIGTERM), %s\n",
			       strerror(errno));
			goto exit;
		}
	}

	rename_old_logs(opt_output_dir);

	fds[INOTIFY_FD].events = POLLIN;
	fds[UDEV_FD].events = POLLIN;
	syslog(LOG_INFO, "Watching elog path: %s\n", elog_path);
	/* Read error/event log until we get termination signal */
	while (!terminate) {
		rotate_srvc_logs = rotate_info_logs = false;
		find_and_read_elog_events(elog_path, opt_output_dir);

		if (rotate_srvc_logs) {
			rotate_logs(opt_output_dir, max_serviceable_logs,
				    OPAL_ELOG_SERVICEABLE);
		}
		if (rotate_info_logs) {
			rotate_logs(opt_output_dir, max_info_logs,
				    OPAL_ELOG_INFORMATIONAL);
		}

		if (extract_opal_dump_cmd)
			check_platform_dump(extract_opal_dump_cmd,
					opt_sysfs, opt_max_dump);

		if (!opt_watch) {
			terminate = 1;
		} else {
			/* We don't care about the content of the inotify
			 * event, we'll just scan the directory anyway
			 */
			rc = poll(fds, sizeof(fds)/sizeof(struct pollfd), POLL_TIMEOUT);
			if (rc == -1) {
				syslog(LOG_ERR, "poll() failed (%d:%s)\n",
				       errno, strerror(errno));
				goto exit;
			}
			if (rc > 0 && fds[INOTIFY_FD].revents) {
				syslog(LOG_DEBUG, "inotify event received on %s\n",
				       sysfs_path);
				if (read(fds[INOTIFY_FD].fd, inotifybuf, sizeof(inotifybuf)) == -1) {
					syslog(LOG_WARNING, "Can not read platform log directory:"
					       " (%d:%s)\n", errno, strerror(errno));
					goto exit;
				}
			}

			if (rc > 0 && fds[UDEV_FD].revents) {
				udev_dev = udev_monitor_receive_device(udev_mon);
				devpath = udev_device_get_devpath(udev_dev);
				if (devpath && strrchr(devpath, '/')) {
					strncpy(elog_str_name, strrchr(devpath, '/'), ELOG_STR_SIZE);
					elog_str_name[sizeof(elog_str_name) - 1] = '\0';
					syslog(LOG_DEBUG, "udev event for elog: %s\n",
					       elog_str_name);
				} else {
					syslog(LOG_DEBUG, "udev event received (no devpath)\n");
				}
				udev_device_unref(udev_dev);
				/* The id of the elog should be in elog_str_name
				 * Perhaps more can be done with the udev information
				 */
			}
		}
		rc = 0;
	}

exit:
	syslog(LOG_NOTICE, "Terminating\n");
	if (udev_mon)
		udev_monitor_unref(udev_mon);
	if (udev)
		udev_unref(udev);
	if (fds[INOTIFY_FD].fd >= 0)
		close(fds[INOTIFY_FD].fd);

	free(extract_opal_dump_cmd);
	closelog();
	return rc;
}
