/* Build three external programs with -DSTAGE=1, 2 and 3. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#if STAGE < 1 || STAGE > 3
#error invalid pipeline stage
#endif

static int barrier(int lane)
{
	char path[48];
	int fd, round, i, j, count;

	snprintf(path, sizeof(path), "/tmp/lane%d-stage%d", lane, STAGE);
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (fd < 0 || close(fd))
		return -1;
	for (round = 0; round < 1000; round++) {
		count = 0;
		for (i = 1; i <= 3; i++) {
			for (j = 1; j <= 3; j++) {
				snprintf(path, sizeof(path),
					 "/tmp/lane%d-stage%d", i, j);
				if (access(path, F_OK) == 0)
					count++;
				else if (errno != ENOENT)
					return -1;
			}
		}
		if (count == 9)
			return 0;
		if (usleep(5000))
			return -1;
	}
	errno = ETIMEDOUT;
	return -1;
}

int main(int argc, char **argv)
{
	int lane;

	if (argc != 2 || argv[1][0] < '1' || argv[1][0] > '3' || argv[1][1])
		return 2;
	lane = argv[1][0] - '0';
	if (barrier(lane)) {
		perror("shellpipe barrier");
		return 3;
	}
#if STAGE != 1
	if (getchar() != lane + (STAGE - 2) * 10 ||
	    getchar() != EOF || ferror(stdin))
		return 4;
#endif
#if STAGE != 3
	if (putchar(lane + (STAGE - 1) * 10) == EOF)
		return 5;
#else
	if (printf("lane%d=%d\n", lane, lane + 20) < 0)
		return 5;
#endif
	return fflush(stdout) ? 6 : 0;
}
