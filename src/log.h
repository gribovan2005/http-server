#ifndef LOG_H
#define LOG_H

enum { LOG_DEBUG, LOG_INFO, LOG_WARN, LOG_ERROR };

int log_open(const char *path, int level, int to_stderr);
int log_reopen(void);
void log_close(void);
void log_set_name(const char *name);
int log_level_parse(const char *s);
int log_enabled(int level);
void log_msg(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#endif
