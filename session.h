/* Private Eloquence session interface. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ELOQUENCE_SESSION_H
#define ELOQUENCE_SESSION_H
#include <stddef.h>
#define ELOQ_TEXT_LIMIT 16384
#define ELOQ_SESSION_FALLBACK (-1)
#define ELOQ_PACKAGE_VERSION "1.4.1-6"
#ifndef ELOQ_BUILD_ID
#define ELOQ_BUILD_ID "development-unpackaged-build"
#endif
struct language;
struct eloq_request {
 char voice[40];
 unsigned char text[ELOQ_TEXT_LIMIT+1];
 size_t bytes;
 int rate,preset;
 const struct language *lang;
};
struct eloq_engine;
int eloq_request_check(struct eloq_request *);
struct eloq_engine *eloq_engine_new(void);
int eloq_engine_prepare(struct eloq_engine *,const struct eloq_request *,int *);
int eloq_engine_render(struct eloq_engine *,const struct eloq_request *,int);
void eloq_engine_cancel(struct eloq_engine *);
int eloq_engine_cancelled(void);
void eloq_engine_drop(struct eloq_engine *);
void eloq_engine_free(struct eloq_engine *);
int eloq_session_command(int,char **);
int eloq_session_client(const struct eloq_request *);
#endif
