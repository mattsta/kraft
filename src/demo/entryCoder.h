#ifndef ENTRY_CODER_H
#define ENTRY_CODER_H

#include "../kraft.h"

/* THE ENTRY TUPLE'S WIDTH: each kraft entry fans out to this many flex
 * slots (idx, term, cmd, data), packed consecutively, so a blob's
 * element count divided by it is the number of entries the blob
 * carries.  Declared here rather than beside the encoder because the
 * embedder performs exactly that division on receive, and a second
 * spelling of it there is a decoder free to disagree with the encoder
 * about how many entries arrived. */
#define ENTRYCODER_SLOTS_PER_ENTRY 4

bool entryCoderEncodeBulk(kraftRpc *rpc, kraftTerm term,
                          kraftStorageCmd originalCmd, const size_t count,
                          const kraftRpcUniqueIndex idx[], const void *data[],
                          const size_t len[]);

bool entryCoderEncode(kraftRpc *rpc, kraftRpcUniqueIndex idx, kraftTerm term,
                      kraftStorageCmd originalCmd, const void *entry,
                      size_t len);
bool entryCoderDecode(kraftRpc *rpc, kraftRpcUniqueIndex *idx, kraftTerm *term,
                      kraftStorageCmd *originalCmd, uint8_t **entry,
                      size_t *len);
void entryCoderFree(kraftRpc *rpc);
#endif /* ENTRY_CODER_H */
