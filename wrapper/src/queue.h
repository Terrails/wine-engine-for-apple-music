/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* The engine's play queue (PlayQueue.Current): sections (history, up next, autoplay...) of
 * PlayQueueItem component models. */
#pragma once
#include "common.h"
#include "page.h"

/* call cb for every item of every queue section; page_item.section is the section index */
void queue_walk(page_item_cb cb, void *ctx, int log_sections);
/* the same in play order, but of the history section only the last `history_max` items (it can be long);
 * returns the history's item count */
UINT32 queue_list(int history_max, page_item_cb cb, void *ctx);
/* PlayQueueItemID of a queue item (0 if it is none) */
UINT64 queue_item_id(IInspectable *item);
/* PlayQueue.PlayPlayQueueItemAsync: jump to that item */
HRESULT queue_play_item(UINT64 id);
/* the same, waited for (5 s at most, pumping); *err is the async error */
HRESULT queue_play_item_wait(UINT64 id, HRESULT *err);
/* PlayQueue.DeletePlayQueueItemsAsync: remove those items (started, not awaited) */
HRESULT queue_delete(const UINT64 *ids, UINT32 n);
/* PlayQueue.MovePlayQueueItemsAsync: move the items right BEFORE item `before` (the call inserts before
 * the given item, not after it; waits up to 2 s) */
HRESULT queue_move_before(const UINT64 *ids, UINT32 n, UINT64 before);
/* PlayQueue.AutoPlayActive / SetAutoPlayEnabledAsync: the engine's autoplay after the queue */
int queue_autoplay(void);
HRESULT queue_set_autoplay(int on);
/* make the queue's sections available (they stay empty until the app's queue panel is open) */
void queue_open(void);
/* the highest PlayQueueItemID in the queue now, history left out (new items get higher ones) */
UINT64 queue_max_id(void);
/* PlayQueueSectionKind */
enum { QUEUE_HISTORY = 1, QUEUE_CURRENT = 2, QUEUE_NEXT_ADDED = 3, QUEUE_NEXT = 4, QUEUE_AUTOPLAY = 5 };
/* PlayQueueItemID of the first item for `adam_id` whose ID is above `after` (0 if none), and
 * the kind of section it is in; history is left out (it can be long) */
UINT64 queue_find(const WCHAR *adam_id, UINT64 after, INT32 *kind);
/* PlayQueueItemIDs of the next-added section other than `except`, in order; returns how many (at most max) */
UINT32 queue_added_ids(UINT64 except, UINT64 *out, UINT32 max);
/* IPlayQueueSection.SectionKind of a queue section (0 if it is none) */
INT32 section_kind(IUnknown *section);

/* the items after the current one, in play order: next-added, next and (with_autoplay) autoplay
 * sections. Returns how many were stored in out (at most max). */
struct queue_entry { UINT64 id; INT32 kind; WCHAR adam[24]; };
int queue_upcoming(struct queue_entry *out, int max, int with_autoplay);
