#include "xhci_test.h"
static uint16_t le16(const unsigned char *p) { return (uint16_t)(p[0]|(unsigned)p[1]<<8); }
static void save_interface(struct usb_device_info *out,uint8_t interface,uint8_t in,uint8_t epout,
                           uint16_t in_packet,uint16_t out_packet,uint8_t in_burst,uint8_t out_burst)
{
    if (out->mass_storage || !in || !epout) { return; }
    out->mass_storage=true; out->interface_number=interface; out->bulk_in=in; out->bulk_out=epout;
    out->bulk_in_packet=in_packet; out->bulk_out_packet=out_packet;
    out->bulk_in_burst=in_burst;out->bulk_out_burst=out_burst;
}
bool usb_parse_device(const unsigned char *p,size_t n,struct usb_device_info *out)
{
    if (!p || !out || n!=18 || p[0]!=18 || p[1]!=1 || !p[17]) { return false; }
    bool super=out->speed==4;
    if (super ? p[7]!=9 || le16(p+2)<0x0300 :
        p[7]!=8 && p[7]!=16 && p[7]!=32 && p[7]!=64) { return false; }
    out->max_packet=super ? 512 : p[7];
    out->usb_version=le16(p+2); out->device_class=p[4];
    out->vendor=le16(p+8); out->product=le16(p+10); out->configurations=p[17]; out->identified=true;
    return true;
}
bool usb_parse_configuration(const unsigned char *p,size_t n,struct usb_device_info *out)
{
    if (!p || !out || n<9 || n>USB_CONFIGURATION_MAX || p[0]!=9 || p[1]!=2 || le16(p+2)!=n || !p[4] || !p[5]) { return false; }
    struct usb_device_info parsed=*out; parsed.configuration=p[5]; parsed.mass_storage=false;
    uint8_t in=0,epout=0,interface=0,in_burst=0,out_burst=0;
    uint16_t in_packet=0,out_packet=0;
    bool super=out->speed==4;
    bool candidate=false,have_interface=false; unsigned endpoint_count=0,expected=0;
    unsigned char interfaces[32]={0}; unsigned interface_count=0;
    for (size_t at=9;at<n;) {
        if (n-at<2 || p[at]<2 || p[at]>n-at) { return false; }
        unsigned size=p[at],type=p[at+1];
        if (type==4) {
            if (size<9 || (have_interface && endpoint_count!=expected)) { return false; }
            if (candidate) { save_interface(&parsed,interface,in,epout,in_packet,out_packet,in_burst,out_burst); }
            have_interface=true;
            if (!p[at+3]) {
                unsigned number=p[at+2];
                if (interfaces[number/8]&(1u<<(number%8))) { return false; }
                interfaces[number/8]|=(unsigned char)(1u<<(number%8)); ++interface_count;
            }
            candidate=p[at+3]==0 && p[at+4]==2 && p[at+5]==8 && p[at+6]==6 && p[at+7]==0x50;
            interface=p[at+2]; in=0; epout=0; in_burst=out_burst=0; endpoint_count=0; expected=p[at+4];
        } else if (type==5) {
            if (!have_interface || size<7 || ++endpoint_count>expected || !((p[at+2])&15) || (p[at+2]&0x70)) { return false; }
            if (candidate && (p[at+3]&3)==2) {
                uint16_t packet=le16(p+at+4);
                uint8_t burst=0;
                if (super) {
                    const unsigned char *companion=p+at+size;
                    if (packet!=1024 || n-at-size<6 || companion[0]!=6 || companion[1]!=48 ||
                        companion[2]>15 || companion[3] || le16(companion+4)) { return false; }
                    burst=companion[2];
                } else if (!packet || packet>512) { return false; }
                if (p[at+2]&0x80) { if (in) { return false; } in=p[at+2]; in_packet=packet;in_burst=burst; }
                else { if (epout) { return false; } epout=p[at+2]; out_packet=packet;out_burst=burst; }
            }
        }
        at+=size;
    }
    if (!have_interface || endpoint_count!=expected || interface_count!=p[4]) { return false; }
    if (candidate) { save_interface(&parsed,interface,in,epout,in_packet,out_packet,in_burst,out_burst); }
    *out=parsed; return true;
}

static bool find_boot_hid(const unsigned char *p,size_t n,unsigned protocol,unsigned minimum,
                          struct usb_boot_keyboard *out)
{
    struct usb_device_info validated={0};
    if (!out || !usb_parse_configuration(p,n,&validated)) { return false; }
    bool boot=false;
    unsigned interface=0;
    for (size_t i=9;i<n;i+=p[i]) {
        const unsigned char *d=p+i;
        if (d[1]==4) {
            boot=!d[3] && d[5]==3 && d[6]==1 && d[7]==protocol;
            interface=d[2];
        } else if (boot && d[1]==5 && (d[2]&0x80) && (d[3]&3)==3 && d[6]) {
            uint16_t packet=le16(d+4);
            if (packet>=minimum && packet<=64) {
                *out=(struct usb_boot_keyboard){interface,d[2],d[6],packet};
                return true;
            }
        }
    }
    return false;
}

bool usb_parse_hub(const unsigned char *p,size_t bytes,struct usb2_hub *out)
{
    if (!p || !out || bytes<9 || p[1]!=0x29 || !p[2] || p[2]>15) { return false; }
    unsigned length=7+2*((p[2]+8)/8);
    /* Some full-speed hubs omit the reserved high byte of the power mask
     * when the port count is divisible by eight. The driver uses neither mask. */
    if ((p[0]!=length && (p[2]%8 || p[0]+1u!=length)) || bytes<p[0]) { return false; }
    uint16_t flags=le16(p+3);
    *out=(struct usb2_hub){.ports=p[2],.power_ms_units=p[5],.tt_think=(flags>>5)&3,.characteristics=flags};
    return true;
}

bool usb_hub_endpoint(const unsigned char *p,size_t n,struct usb_boot_keyboard *out)
{
    struct usb_device_info info={0};
    if (!out || !usb_parse_configuration(p,n,&info)) { return false; }
    bool hub=false;
    unsigned interface=0;
    for (size_t i=9;i<n;i+=p[i]) {
        const unsigned char *d=p+i;
        if (d[1]==4) { hub=!d[3] && d[5]==9;interface=d[2]; }
        else if (hub && d[1]==5 && (d[2]&0x80) && (d[3]&3)==3 && d[6] &&
                 le16(d+4)>0 && le16(d+4)<=64) {
            *out=(struct usb_boot_keyboard){interface,d[2],d[6],le16(d+4)};
            return true;
        }
    }
    return false;
}

bool usb_find_boot_keyboard(const unsigned char *p,size_t n,struct usb_boot_keyboard *out)
{ return find_boot_hid(p,n,1,8,out); }

bool usb_find_boot_mouse(const unsigned char *p,size_t n,struct usb_boot_keyboard *out)
{ return find_boot_hid(p,n,2,3,out); }

bool usb_decode_boot_mouse(const unsigned char *report,size_t bytes,struct usb_pointer_event *out)
{
    if (!report || bytes<3 || !out) { return false; }
    *out=(struct usb_pointer_event){.dx=report[1]<128 ? report[1] : (int)report[1]-256,
        .dy=report[2]<128 ? report[2] : (int)report[2]-256,.buttons=report[0]&7};
    if (bytes==4) { out->wheel=report[3]<128 ? report[3] : (int)report[3]-256; }
    return true;
}
