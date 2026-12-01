#!/usr/bin/env python3
"""Apply the small single-session/no-pipe adaptation needed by maiOS."""

from pathlib import Path
import sys


def replace_once(path: Path, old: str, new: str) -> None:
    source = path.read_text()
    if new in source:
        return
    if old in source:
        path.write_text(source.replace(old, new, 1))
    else:
        raise SystemExit(f"maiOS Dropbear patch context not found: {path.name}")


source_dir = Path(sys.argv[1])
replace_once(
    source_dir / "svr-main.c",
    '''\t\t\tif (pipe(childpipe) < 0) {
\t\t\t\tTRACE(("error creating child pipe"))
\t\t\t\tgoto out;
\t\t\t}

#if DEBUG_NOFORK
\t\t\tfork_ret = 0;
#else
\t\t\tfork_ret = fork();
#endif''',
    '''#if DEBUG_NOFORK
\t\t\tchildpipe[0] = childpipe[1] = -1;
\t\t\tfork_ret = 0;
#else
\t\t\tif (pipe(childpipe) < 0) {
\t\t\t\tTRACE(("error creating child pipe"))
\t\t\t\tgoto out;
\t\t\t}

\t\t\tfork_ret = fork();
#endif''',
)

replace_once(
    source_dir / "common-session.c",
    '''#if DROPBEAR_FUZZ
\tif (!fuzz.fuzzing)
#endif
\t{
\tif (pipe(ses.signal_pipe) < 0) {
\t\tdropbear_exit("Signal pipe failed");
\t}
\tsetnonblocking(ses.signal_pipe[0]);
\tsetnonblocking(ses.signal_pipe[1]);
\tses.maxfd = MAX(ses.maxfd, ses.signal_pipe[0]);
\tses.maxfd = MAX(ses.maxfd, ses.signal_pipe[1]);
\t}''',
    '''#if DEBUG_NOFORK
\tses.signal_pipe[0] = ses.signal_pipe[1] = -1;
#else
#if DROPBEAR_FUZZ
\tif (!fuzz.fuzzing)
#endif
\t{
\tif (pipe(ses.signal_pipe) < 0) {
\t\tdropbear_exit("Signal pipe failed");
\t}
\tsetnonblocking(ses.signal_pipe[0]);
\tsetnonblocking(ses.signal_pipe[1]);
\tses.maxfd = MAX(ses.maxfd, ses.signal_pipe[0]);
\tses.maxfd = MAX(ses.maxfd, ses.signal_pipe[1]);
\t}
#endif''',
)

replace_once(
    source_dir / "sshpty.c",
    'name = ttyname(*ttyfd);',
    'name = "/dev/pts/0"; /* maiOS currently provides one PTY pair. */',
)

replace_once(
    source_dir / "svr-chansession.c",
    '''#if !DROPBEAR_SVR_DROP_PRIVS
	svr_switch_user();
#endif''',
    '''#if !DROPBEAR_SVR_DROP_PRIVS && !DEBUG_NOFORK
	svr_switch_user();
#endif''',
)

replace_once(
    source_dir / "sshpty.c",
    '''pty_make_controlling_tty(int *ttyfd, const char *tty_name)
{
	int fd;''',
    '''pty_make_controlling_tty(int *ttyfd, const char *tty_name)
{
#if DEBUG_NOFORK
	/* maiOS PTYs provide stdio directly; there is no Linux session tty. */
	(void)ttyfd;
	(void)tty_name;
	return;
#endif
	int fd;''',
)

replace_once(
    source_dir / "svr-chansession.c",
    '''	if (pid < 0)
		return DROPBEAR_FAILURE;''',
    '''	if (pid < 0) {
		dropbear_log(LOG_WARNING, "maiOS PTY child fork failed: %s", strerror(errno));
		return DROPBEAR_FAILURE;
	}''',
)

replace_once(
    source_dir / "sshpty.c",
    '''{
	struct group *grp;
	gid_t gid;''',
    '''{
#if DEBUG_NOFORK
	(void)pw;
	(void)tty_name;
	return;
#else
	struct group *grp;
	gid_t gid;''',
)

replace_once(
    source_dir / "sshpty.c",
    '''	if ((st.st_mode & (S_IRWXU|S_IRWXG|S_IRWXO)) != mode) {
		if (chmod(tty_name, mode) < 0) {
			if (errno == EROFS &&
			    (st.st_mode & (S_IRGRP | S_IROTH)) == 0) {
				dropbear_log(LOG_ERR,
					"chmod(%.100s, 0%o) failed: %.100s",
					tty_name, mode, strerror(errno));
			} else {
				dropbear_exit("chmod(%.100s, 0%o) failed: %.100s",
				    tty_name, mode, strerror(errno));
			}
		}
	}
}''',
    '''	if ((st.st_mode & (S_IRWXU|S_IRWXG|S_IRWXO)) != mode) {
		if (chmod(tty_name, mode) < 0) {
			if (errno == EROFS &&
			    (st.st_mode & (S_IRGRP | S_IROTH)) == 0) {
				dropbear_log(LOG_ERR,
					"chmod(%.100s, 0%o) failed: %.100s",
					tty_name, mode, strerror(errno));
			} else {
				dropbear_exit("chmod(%.100s, 0%o) failed: %.100s",
				    tty_name, mode, strerror(errno));
			}
		}
	}
#endif
}''',
)

replace_once(
    source_dir / "common-session.c",
    '''#if DROPBEAR_FUZZ
\t\tif (!fuzz.fuzzing) 
#endif
\t\t{
\t\tdropbear_fd_set(ses.signal_pipe[0], &readfd);
\t\t}''',
    '''#if !DEBUG_NOFORK
#if DROPBEAR_FUZZ
\t\tif (!fuzz.fuzzing) 
#endif
\t\t{
\t\tdropbear_fd_set(ses.signal_pipe[0], &readfd);
\t\t}
#endif''',
)

replace_once(
    source_dir / "common-session.c",
    '''\t\tif (FD_ISSET(ses.signal_pipe[0], &readfd)) {
\t\t\tchar x;
\t\t\tTRACE(("signal pipe set"))
\t\t\twhile (read(ses.signal_pipe[0], &x, 1) > 0) {}
\t\t\tses.channel_signal_pending = 1;
\t\t}''',
    '''#if !DEBUG_NOFORK
\t\tif (FD_ISSET(ses.signal_pipe[0], &readfd)) {
\t\t\tchar x;
\t\t\tTRACE(("signal pipe set"))
\t\t\twhile (read(ses.signal_pipe[0], &x, 1) > 0) {}
\t\t\tses.channel_signal_pending = 1;
\t\t}
#endif''',
)

replace_once(
    source_dir / "svr-chansession.c",
    """	if (!ses.channel_signal_pending) {
		return;
	}""",
    """#if !DEBUG_NOFORK
	if (!ses.channel_signal_pending) {
		return;
	}
#endif
	/* maiOS select is nonblocking and there is no SIGCHLD signal pipe.
	 * Reap exited shells on each pass so their channels can close. */""",
)
