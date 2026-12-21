/* libpcap stand-ins for wfb-ng's rx.cpp.
 *
 * wfb-ng's rx.cpp also contains the pcap-based Receiver used by the Linux wfb_rx tool.
 * The GS never constructs it: frames come from devourer (the USB driver), and only the
 * Aggregator classes are used. Linking PixelPilot's prebuilt libpcap.a instead would pull
 * fad-getad.o and with it getifaddrs(), which needs API 24 (the phone app targets 23).
 * Every function fails, so a mistaken use of the Receiver reports an error instead of
 * running. */

#include <stddef.h>
#include <pcap.h>

static char s_stub_error[] = "pcap is not available in the ground station";

//===================================================================================
//===================================================================================
// Fails without an error text (no capture source exists).
pcap_t* pcap_create(const char* source, char* errbuf)
{
    (void)source;
    if (errbuf != NULL)
    {
        errbuf[0] = '\0';
    }
    return NULL;
}

//===================================================================================
//===================================================================================
// Fails: no pcap handle exists.
int pcap_set_snaplen(pcap_t* p, int snaplen)
{
    (void)p;
    (void)snaplen;
    return -1;
}

//===================================================================================
//===================================================================================
// Fails: no pcap handle exists.
int pcap_set_promisc(pcap_t* p, int promisc)
{
    (void)p;
    (void)promisc;
    return -1;
}

//===================================================================================
//===================================================================================
// Fails: no pcap handle exists.
int pcap_set_timeout(pcap_t* p, int timeout)
{
    (void)p;
    (void)timeout;
    return -1;
}

//===================================================================================
//===================================================================================
// Fails: no pcap handle exists.
int pcap_set_immediate_mode(pcap_t* p, int immediate)
{
    (void)p;
    (void)immediate;
    return -1;
}

//===================================================================================
//===================================================================================
// Fails: no pcap handle exists.
int pcap_set_buffer_size(pcap_t* p, int size)
{
    (void)p;
    (void)size;
    return -1;
}

//===================================================================================
//===================================================================================
// Fails: no pcap handle exists.
int pcap_activate(pcap_t* p)
{
    (void)p;
    return -1;
}

//===================================================================================
//===================================================================================
// Fails: no pcap handle exists.
int pcap_setnonblock(pcap_t* p, int nonblock, char* errbuf)
{
    (void)p;
    (void)nonblock;
    (void)errbuf;
    return -1;
}

//===================================================================================
//===================================================================================
// Fails: no pcap handle exists.
int pcap_datalink(pcap_t* p)
{
    (void)p;
    return -1;
}

//===================================================================================
//===================================================================================
// Returns the fixed "not available" error text.
char* pcap_geterr(pcap_t* p)
{
    (void)p;
    return s_stub_error;
}

//===================================================================================
//===================================================================================
// Fails: no filter can be compiled.
int pcap_compile(pcap_t* p, struct bpf_program* fp, const char* str, int optimize, bpf_u_int32 netmask)
{
    (void)p;
    (void)fp;
    (void)str;
    (void)optimize;
    (void)netmask;
    return -1;
}

//===================================================================================
//===================================================================================
// Fails: no pcap handle exists.
int pcap_setfilter(pcap_t* p, struct bpf_program* fp)
{
    (void)p;
    (void)fp;
    return -1;
}

//===================================================================================
//===================================================================================
// Nothing to free.
void pcap_freecode(struct bpf_program* fp)
{
    (void)fp;
}

//===================================================================================
//===================================================================================
// Fails: no pcap handle exists.
int pcap_get_selectable_fd(pcap_t* p)
{
    (void)p;
    return -1;
}

//===================================================================================
//===================================================================================
// Returns no packet.
const u_char* pcap_next(pcap_t* p, struct pcap_pkthdr* h)
{
    (void)p;
    (void)h;
    return NULL;
}

//===================================================================================
//===================================================================================
// Nothing to close.
void pcap_close(pcap_t* p)
{
    (void)p;
}
