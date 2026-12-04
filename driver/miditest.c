// Lists MIDI endpoints, sends test messages to QUAD-CAPTURE and prints what comes back.
#include <CoreMIDI/CoreMIDI.h>
#include <stdio.h>
static MIDIEndpointRef find(bool source) {
    ItemCount n = source ? MIDIGetNumberOfSources() : MIDIGetNumberOfDestinations();
    MIDIEndpointRef found = 0;
    for (ItemCount i = 0; i < n; i++) {
        MIDIEndpointRef e = source ? MIDIGetSource(i) : MIDIGetDestination(i);
        CFStringRef name; char c[128] = "";
        if (MIDIObjectGetStringProperty(e, kMIDIPropertyDisplayName, &name) == 0) { CFStringGetCString(name, c, sizeof c, kCFStringEncodingUTF8); CFRelease(name); }
        printf("%s %lu: %s\n", source ? "source" : "dest  ", (unsigned long)i, c);
        if (strstr(c, "QUAD-CAPTURE")) found = e;
    }
    return found;
}
static long got;
static void rd(const MIDIPacketList *pl, void *a, void *b) {
    const MIDIPacket *p = &pl->packet[0];
    for (UInt32 i = 0; i < pl->numPackets; i++, p = MIDIPacketNext(p)) {
        printf("received:"); for (int k = 0; k < p->length; k++) printf(" %02x", p->data[k]); printf("\n"); got += p->length;
    }
}
int main(int argc, char **argv) {
    double secs = argc > 1 ? atof(argv[1]) : 3;
    MIDIClientRef c; MIDIClientCreate(CFSTR("qc miditest"), NULL, NULL, &c);
    MIDIEndpointRef s = find(true), d = find(false);
    if (!s || !d) { printf("QUAD-CAPTURE MIDI ports not found\n"); return 1; }
    MIDIPortRef in, out; MIDIInputPortCreate(c, CFSTR("in"), rd, NULL, &in); MIDIOutputPortCreate(c, CFSTR("out"), &out);
    MIDIPortConnectSource(in, s, NULL);
    Byte buf[256]; MIDIPacketList *pl = (MIDIPacketList *)buf; MIDIPacket *p = MIDIPacketListInit(pl);
    Byte on[] = { 0x90, 60, 100 }, off[] = { 0x80, 60, 0 }, sx[] = { 0xf0, 0x7e, 0x7f, 0x06, 0x01, 0xf7 };
    p = MIDIPacketListAdd(pl, sizeof buf, p, 0, 3, on);
    p = MIDIPacketListAdd(pl, sizeof buf, p, 0, 3, off);
    p = MIDIPacketListAdd(pl, sizeof buf, p, 0, sizeof sx, sx);
    printf("send: %d\n", (int)MIDISend(out, d, pl));
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, secs, false);
    printf("received %ld bytes\n", got);
}
