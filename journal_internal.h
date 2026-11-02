// SPDX-License-Identifier: GPL-2.0-only OR MIT
#ifndef _JOURNAL_INTERNAL_H
#define _JOURNAL_INTERNAL_H

#include "briefs_journal.h"

/* Helpers shared between journal.c and journal_replay.c. */
int verify_record_checksum(struct journal_record_hdr *rh, const void *data);
void journal_refresh_free_counts(struct briefs_journal *j);

#endif /* _JOURNAL_INTERNAL_H */
