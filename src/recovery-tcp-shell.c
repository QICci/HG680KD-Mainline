// SPDX-License-Identifier: MIT
// TBX2-2 recovery raw TCP root shell server.
// Unlike BusyBox telnetd, this does not allocate a PTY, so it works with
// the minimal recovery kernel where legacy PTYs are disabled.

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static void reap_children(int sig)
{
	(void)sig;
	while (waitpid(-1, NULL, WNOHANG) > 0)
		;
}

int main(int argc, char **argv)
{
	int port = 23;
	int s, c, one = 1;
	struct sockaddr_in addr;
	pid_t pid;

	if (argc == 3 && strcmp(argv[1], "-p") == 0)
		port = atoi(argv[2]);
	if (port <= 0 || port > 65535) {
		fprintf(stderr, "invalid port\n");
		return 2;
	}

	signal(SIGCHLD, reap_children);
	signal(SIGPIPE, SIG_IGN);

	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) {
		perror("socket");
		return 1;
	}
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons((unsigned short)port);
	if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("bind");
		return 1;
	}
	if (listen(s, 4) < 0) {
		perror("listen");
		return 1;
	}

	for (;;) {
		c = accept(s, NULL, NULL);
		if (c < 0) {
			if (errno == EINTR)
				continue;
			perror("accept");
			sleep(1);
			continue;
		}
		pid = fork();
		if (pid == 0) {
			close(s);
			setsid();
			dup2(c, STDIN_FILENO);
			dup2(c, STDOUT_FILENO);
			dup2(c, STDERR_FILENO);
			if (c > STDERR_FILENO)
				close(c);
			write(STDOUT_FILENO,
			      "TBX2-2 RECOVERY ROOT SHELL\r\n", 28);
			execl("/bin/sh", "sh", "-i", (char *)NULL);
			write(STDERR_FILENO, "exec /bin/sh failed\r\n", 21);
			_exit(127);
		}
		close(c);
	}
}
