/* Native Node-API bridge for direct mmap-backed Reader views.
 * Implementation is split by responsibility to keep the mapping/lease code
 * separate from the asynchronous read loop and JavaScript bindings.
 */
#include "ipc_reader_addon/lifecycle.inc"
#include "ipc_reader_addon/reader_loop.inc"
#include "ipc_reader_addon/napi_api.inc"
