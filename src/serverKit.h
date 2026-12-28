#ifndef SERVER_KIT_H
#define SERVER_KIT_H

#include "kraft.h"

/* Send `node` an advisory GOAWAY (see serverKit.c). */
void serverKitSendGoAway(kraftState *state, kraftNode *node);

#endif /* SERVER_KIT_H */
