/* Link-time stand-in for the console's libSceVideodec2, which the payload SDK
 * has no stub for. Only the names matter: the app converter turns each into
 * an import of the system's own library. Built by `make app` into
 * build/app/stubs/libSceVideodec2.so. */

#define STUB(name) \
    int name(void) { return -1; }

STUB(sceVideodec2QueryComputeMemoryInfo)
STUB(sceVideodec2AllocateComputeQueue)
STUB(sceVideodec2ReleaseComputeQueue)
STUB(sceVideodec2QueryDecoderMemoryInfo)
STUB(sceVideodec2CreateDecoder)
STUB(sceVideodec2DeleteDecoder)
STUB(sceVideodec2Reset)
STUB(sceVideodec2Decode)
STUB(sceVideodec2Flush)
