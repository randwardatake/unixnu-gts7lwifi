/* gts7sh: a small interactive shell for iPadOS 17.
 *
 * iPadOS ships no shell at all (see drivers/QcomXnuUsbDebug/README.md), so
 * the USB shell payload has to bring one. This is deliberately small: words and quotes, ';' command
 * lists, < > >> redirection, a few builtins, and execvp for everything else.
 * It runs on the PTY slave, so line editing and echo come from the tty line
 * discipline; no readline is needed.
 *
 * Build:
 *   xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=17.0 \
 *       -O2 -Wall -Wextra -o gts7sh gts7sh.c
 */
#include <sys/types.h>
#include <sys/wait.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_ARGS 64

static int
split_words(char *line, char **argv, int max)
{
	int argc = 0;
	char *p = line;

	while (*p != '\0' && argc < max - 1) {
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		argv[argc++] = p;
		while (*p != '\0' && *p != ' ' && *p != '\t') {
			if (*p == '\'' || *p == '"') {
				char quote = *p++;
				char *dst = p;

				while (*p != '\0' && *p != quote) {
					*dst++ = *p++;
				}
				if (*p == quote) {
					p++;
				}
				memmove(dst, p, strlen(p) + 1);
				p = dst;
			} else if (*p == '\\' && p[1] != '\0') {
				memmove(p, p + 1, strlen(p));
				p++;
			} else {
				p++;
			}
		}
		if (*p != '\0') {
			*p++ = '\0';
		}
	}
	argv[argc] = NULL;
	return argc;
}

/* Expand $NAME/${NAME} outside single quotes. The result is handed to
 * split_words, which does the quote removal. */
static char *
expand_line(const char *in)
{
	size_t cap = strlen(in) + 256;
	size_t n = 0;
	char *out = malloc(cap);
	int squote = 0;
	int dquote = 0;

	if (out == NULL) {
		return NULL;
	}
	for (size_t i = 0; in[i] != '\0';) {
		char c = in[i];

		if (c == '\\' && in[i + 1] != '\0') {
			if (n + 3 > cap) {
				cap *= 2;
				out = realloc(out, cap);
				if (out == NULL) {
					return NULL;
				}
			}
			out[n++] = in[i++];
			out[n++] = in[i++];
			continue;
		}
		if (c == '\'' && !dquote) {
			squote = !squote;
		} else if (c == '"' && !squote) {
			dquote = !dquote;
		} else if (c == '$' && !squote) {
			char name[128];
			size_t k = 0;
			size_t j = i + 1;

			if (in[j] == '{') {
				j++;
				while (in[j] != '\0' && in[j] != '}' &&
				    k < sizeof(name) - 1) {
					name[k++] = in[j++];
				}
				if (in[j] == '}') {
					j++;
				}
			} else {
				while (in[j] != '\0' && k < sizeof(name) - 1 &&
				    (isalnum((unsigned char)in[j]) ||
				    in[j] == '_')) {
					name[k++] = in[j++];
				}
			}
			name[k] = '\0';
			if (k != 0) {
				const char *v = getenv(name);
				size_t vl;

				if (v == NULL) {
					v = "";
				}
				vl = strlen(v);
				while (n + vl + 1 > cap) {
					cap *= 2;
					out = realloc(out, cap);
					if (out == NULL) {
						return NULL;
					}
				}
				memcpy(out + n, v, vl);
				n += vl;
				i = j;
				continue;
			}
		}
		if (n + 2 > cap) {
			cap *= 2;
			out = realloc(out, cap);
			if (out == NULL) {
				return NULL;
			}
		}
		out[n++] = c;
		i++;
	}
	out[n] = '\0';
	return out;
}

static int
cmp_str(const void *a, const void *b)
{
	const char *sa = *(const char *const *)a;
	const char *sb = *(const char *const *)b;

	return strcmp(sa, sb);
}

static int
is_builtin(const char *name)
{
	return strcmp(name, "cd") == 0 || strcmp(name, "pwd") == 0 ||
	    strcmp(name, "exit") == 0 || strcmp(name, "help") == 0 ||
	    strcmp(name, "echo") == 0 || strcmp(name, "export") == 0 ||
	    strcmp(name, "cat") == 0 || strcmp(name, "ls") == 0 ||
	    strcmp(name, "sleep") == 0 || strcmp(name, "kill") == 0;
}

static int
run_builtin(int argc, char **argv, int *exit_code)
{
	if (strcmp(argv[0], "cd") == 0) {
		const char *dir = argc > 1 ? argv[1] :
		    (getenv("HOME") ? getenv("HOME") : "/");

		if (chdir(dir) != 0) {
			fprintf(stderr, "cd: %s: %s\n", dir, strerror(errno));
			return 1;
		}
		return 0;
	}
	if (strcmp(argv[0], "pwd") == 0) {
		char cwd[PATH_MAX];

		if (getcwd(cwd, sizeof(cwd)) != NULL) {
			printf("%s\n", cwd);
		}
		return 0;
	}
	if (strcmp(argv[0], "exit") == 0) {
		*exit_code = argc > 1 ? atoi(argv[1]) : 0;
		return -1;
	}
	if (strcmp(argv[0], "help") == 0) {
		printf("gts7sh builtins: cd pwd echo export help exit "
		    "cat ls sleep kill\n"
		    "syntax: cmd [args] [< in] [> out] [>> out] [; cmd ...]\n"
		    "no pipes or job control in this version\n");
		return 0;
	}
	if (strcmp(argv[0], "echo") == 0) {
		for (int i = 1; i < argc; i++) {
			printf("%s%s", i > 1 ? " " : "", argv[i]);
		}
		printf("\n");
		return 0;
	}
	if (strcmp(argv[0], "export") == 0) {
		for (int i = 1; i < argc; i++) {
			char *eq = strchr(argv[i], '=');

			if (eq != NULL) {
				*eq = '\0';
				setenv(argv[i], eq + 1, 1);
				*eq = '=';
			}
		}
		return 0;
	}
	if (strcmp(argv[0], "cat") == 0) {
		if (argc < 2) {
			fprintf(stderr, "cat: usage: cat FILE...\n");
			return 1;
		}
		int rc = 0;

		for (int i = 1; i < argc; i++) {
			int fd;

			if (strcmp(argv[i], "-") == 0) {
				fd = STDIN_FILENO;
			} else {
				fd = open(argv[i], O_RDONLY);
				if (fd < 0) {
					perror(argv[i]);
					rc = 1;
					continue;
				}
			}
			for (;;) {
				char buf[8192];
				ssize_t n = read(fd, buf, sizeof(buf));

				if (n < 0) {
					perror(fd == STDIN_FILENO ? "cat" : argv[i]);
					rc = 1;
					break;
				}
				if (n == 0) {
					break;
				}
				char *p = buf;
				ssize_t rem = n;

				while (rem > 0) {
					ssize_t w = write(STDOUT_FILENO, p, (size_t)rem);

					if (w < 0) {
						perror("cat");
						rc = 1;
						rem = 0;
						break;
					}
					p += w;
					rem -= w;
				}
				if (rc != 0) {
					break;
				}
			}
			if (fd != STDIN_FILENO) {
				close(fd);
			}
		}
		return rc;
	}
	if (strcmp(argv[0], "ls") == 0) {
		int show_all = 0;
		char *paths[64];
		int npaths = 0;

		for (int i = 1; i < argc; i++) {
			if (strcmp(argv[i], "-a") == 0) {
				show_all = 1;
			} else if (npaths < 64) {
				paths[npaths++] = argv[i];
			}
		}
		if (npaths == 0) {
			paths[0] = ".";
			npaths = 1;
		}
		int rc = 0;
		int multi = npaths > 1;

		for (int p = 0; p < npaths; p++) {
			struct stat st;

			if (stat(paths[p], &st) != 0) {
				perror(paths[p]);
				rc = 1;
				continue;
			}
			if (!S_ISDIR(st.st_mode)) {
				printf("%s\n", paths[p]);
				continue;
			}
			DIR *d = opendir(paths[p]);

			if (d == NULL) {
				perror(paths[p]);
				rc = 1;
				continue;
			}
			char **names = NULL;
			size_t nnames = 0;
			size_t cap = 0;
			struct dirent *e;

			while ((e = readdir(d)) != NULL) {
				if (!show_all && e->d_name[0] == '.') {
					continue;
				}
				if (nnames == cap) {
					cap = cap ? cap * 2 : 64;
					char **tmp = realloc(names,
					    cap * sizeof(char *));

					if (tmp == NULL) {
						perror("ls");
						rc = 1;
						break;
					}
					names = tmp;
				}
				names[nnames] = strdup(e->d_name);
				if (names[nnames] == NULL) {
					perror("ls");
					rc = 1;
					break;
				}
				nnames++;
			}
			closedir(d);
			if (rc != 0) {
				for (size_t i = 0; i < nnames; i++) {
					free(names[i]);
				}
				free(names);
				continue;
			}
			qsort(names, nnames, sizeof(char *), cmp_str);
			if (multi) {
				printf("%s:\n", paths[p]);
			}
			for (size_t i = 0; i < nnames; i++) {
				char full[PATH_MAX];
				struct stat est;
				int isdir = 0;

				snprintf(full, sizeof(full), "%s/%s",
				    paths[p], names[i]);
				if (stat(full, &est) == 0 &&
				    S_ISDIR(est.st_mode)) {
					isdir = 1;
				}
				printf("%s%s\n", names[i],
				    isdir ? "/" : "");
				free(names[i]);
			}
			free(names);
		}
		return rc;
	}
	if (strcmp(argv[0], "sleep") == 0) {
		if (argc < 2) {
			fprintf(stderr, "sleep: usage: sleep SECONDS\n");
			return 1;
		}
		char *end = NULL;
		double secs = strtod(argv[1], &end);

		if (end == argv[1] || *end != '\0' || secs < 0) {
			fprintf(stderr, "sleep: invalid time interval '%s'\n",
			    argv[1]);
			return 1;
		}
		struct timespec ts;

		ts.tv_sec = (time_t)secs;
		ts.tv_nsec = (long)((secs - (double)ts.tv_sec) * 1e9);
		if (ts.tv_nsec < 0) {
			ts.tv_nsec = 0;
		}
		if (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec += ts.tv_nsec / 1000000000L;
			ts.tv_nsec %= 1000000000L;
		}
		while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
		}
		return 0;
	}
	if (strcmp(argv[0], "kill") == 0) {
		int sig = SIGTERM;
		int i = 1;

		if (argc >= 2 && argv[1][0] == '-') {
			const char *s = argv[1] + 1;

			if (strcmp(s, "HUP") == 0 || strcmp(s, "1") == 0) {
				sig = SIGHUP;
			} else if (strcmp(s, "KILL") == 0 ||
			    strcmp(s, "9") == 0) {
				sig = SIGKILL;
			} else if (strcmp(s, "TERM") == 0 ||
			    strcmp(s, "15") == 0) {
				sig = SIGTERM;
			} else if (strcmp(s, "INT") == 0 ||
			    strcmp(s, "2") == 0) {
				sig = SIGINT;
			} else {
				char *end = NULL;
				long n = strtol(s, &end, 10);

				if (*end != '\0' || n <= 0) {
					fprintf(stderr,
					    "kill: invalid signal '%s'\n", s);
					return 1;
				}
				sig = (int)n;
			}
			i = 2;
		}
		if (i >= argc) {
			fprintf(stderr, "kill: usage: kill [-SIGNAL] PID...\n");
			return 1;
		}
		int rc = 0;

		for (; i < argc; i++) {
			char *end = NULL;
			long pid = strtol(argv[i], &end, 10);

			if (*end != '\0' || pid <= 0) {
				fprintf(stderr, "kill: invalid pid '%s'\n",
				    argv[i]);
				rc = 1;
				continue;
			}
			if (kill((pid_t)pid, sig) != 0) {
				perror("kill");
				rc = 1;
			}
		}
		return rc;
	}

	return 0;
}

static int
run_command(char *cmd)
{
	char *argv[MAX_ARGS];
	char *in_path = NULL;
	char *out_path = NULL;
	int append = 0;
	int argc;
	int exit_code = 0;

	while (*cmd == ' ' || *cmd == '\t') {
		cmd++;
	}
	{
		size_t len = strlen(cmd);

		while (len > 0 && (cmd[len - 1] == '\n' ||
		    cmd[len - 1] == '\r')) {
			cmd[--len] = '\0';
		}
	}
	if (*cmd == '\0' || *cmd == '#') {
		return 0;
	}
	argc = split_words(cmd, argv, MAX_ARGS);
	if (argc == 0) {
		return 0;
	}

	for (int i = 0; i < argc; i++) {
		if (strcmp(argv[i], "<") == 0 && i + 1 < argc) {
			in_path = argv[i + 1];
			for (int j = i; j + 2 <= argc; j++) {
				argv[j] = argv[j + 2];
			}
			argc -= 2;
			i--;
		} else if ((strcmp(argv[i], ">") == 0 ||
		    strcmp(argv[i], ">>") == 0) && i + 1 < argc) {
			append = strcmp(argv[i], ">>") == 0;
			out_path = argv[i + 1];
			for (int j = i; j + 2 <= argc; j++) {
				argv[j] = argv[j + 2];
			}
			argc -= 2;
			i--;
		}
	}
	if (argc == 0) {
		return 0;
	}
	if (is_builtin(argv[0]) && in_path == NULL && out_path == NULL) {
		int r = run_builtin(argc, argv, &exit_code);

		if (r < 0) {
			exit(exit_code);
		}
		return r;
	}

	pid_t pid = fork();
	if (pid < 0) {
		fprintf(stderr, "fork: %s\n", strerror(errno));
		return 1;
	}
	if (pid == 0) {
		if (in_path != NULL) {
			int fd = open(in_path, O_RDONLY);

			if (fd < 0) {
				perror(in_path);
				_exit(1);
			}
			dup2(fd, STDIN_FILENO);
			close(fd);
		}
		if (out_path != NULL) {
			int fd = open(out_path, O_WRONLY | O_CREAT |
			    (append ? O_APPEND : O_TRUNC), 0644);

			if (fd < 0) {
				perror(out_path);
				_exit(1);
			}
			dup2(fd, STDOUT_FILENO);
			close(fd);
		}
		execvp(argv[0], argv);
		fprintf(stderr, "%s: %s\n", argv[0], strerror(errno));
		_exit(errno == ENOENT ? 127 : 126);
	}
	{
		int status;

		while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
		}
		if (WIFEXITED(status)) {
			return WEXITSTATUS(status);
		}
		if (WIFSIGNALED(status)) {
			printf("[signal %d]\n", WTERMSIG(status));
			return 128 + WTERMSIG(status);
		}
	}
	return 0;
}

static void
run_line(char *line)
{
	char *save = NULL;
	char *cmd = strtok_r(line, ";", &save);

	while (cmd != NULL) {
		(void)run_command(cmd);
		cmd = strtok_r(NULL, ";", &save);
	}
}

int
main(int argc, char **argv)
{
	char *line = NULL;
	size_t cap = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 2 && strcmp(argv[1], "-c") == 0) {
		run_line(argv[2]);
		return 0;
	}
	for (;;) {
		char cwd[PATH_MAX];

		if (getcwd(cwd, sizeof(cwd)) == NULL) {
			strcpy(cwd, "/");
		}
		printf("gts7sh:%s# ", cwd);
		if (getline(&line, &cap, stdin) < 0) {
			printf("\n");
			break;
		}
		{
			char *expanded = expand_line(line);

			if (expanded != NULL) {
				run_line(expanded);
				free(expanded);
			}
		}
	}
	free(line);
	return 0;
}
