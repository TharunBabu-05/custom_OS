#include "xhci_test.h"
static uint16_t le16(const unsigned char *p) { return (uint16_t)(p[0]|(unsigned)p[1]<<8); }

/* Called only after the configuration walk has checked descriptor bounds. */
static struct usb_ecm_info find_ecm(const unsigned char *p,size_t n,bool super)
{
    struct usb_ecm_info ecm={0};
    bool control=false,found=false,have_union=false,have_identity=false;
    for (size_t i=9;i<n;i+=p[i]) {
        const unsigned char *d=p+i;
        if (d[1]==4) {
            control=!d[3] && d[5]==2 && d[6]==6 && d[7]==0;
            if (control) {
                if (found) { return (struct usb_ecm_info){0}; }
                found=true;ecm.control_interface=d[2];
            }
        } else if (control && d[1]==0x24 && d[0]>=3) {
            if (d[2]==6 && d[0]==5 && d[3]==ecm.control_interface && d[4]!=d[3] && !have_union) {
                have_union=true;ecm.data_interface=d[4];
            } else if (d[2]==15 && d[0]>=13 && !have_identity) {
                have_identity=true;ecm.mac_index=d[3];ecm.max_segment=le16(d+8);
            } else if (d[2]==6 || d[2]==15) { return (struct usb_ecm_info){0}; }
        } else if (control && d[1]==5 && (d[2]&0x80) && (d[3]&3)==3 && le16(d+4)>=8 && d[6]) {
            if (ecm.notify) { return (struct usb_ecm_info){0}; }
            ecm.notify=d[2];
        }
    }
    if (!have_union || !have_identity || !ecm.mac_index || ecm.max_segment<1514 || !ecm.notify) {
        return (struct usb_ecm_info){0};
    }
    bool idle=false;
    for (size_t i=9;i<n;i+=p[i]) {
        const unsigned char *d=p+i;
        if (d[1]!=4 || d[2]!=ecm.data_interface || d[5]!=10 || d[6] || d[7]) { continue; }
        if (!d[3] && !d[4]) { idle=true;continue; }
        if (!d[3] || d[4]!=2) { continue; }
        struct usb_ecm_info alternate=ecm;
        alternate.alternate=d[3];
        for (size_t j=i+d[0];j<n && p[j+1]!=4;j+=p[j]) {
            const unsigned char *e=p+j;
            if (e[1]!=5 || (e[3]&3)!=2) { continue; }
            uint16_t packet=le16(e+4);
            if (!(packet==8 || packet==16 || packet==32 || packet==64 || packet==512 || (super && packet==1024))) {
                continue;
            }
            if (e[2]&0x80) { alternate.bulk_in=e[2];alternate.in_packet=packet; }
            else { alternate.bulk_out=e[2];alternate.out_packet=packet; }
        }
        if (alternate.bulk_in && alternate.bulk_out && !ecm.alternate) { ecm=alternate; }
    }
    return idle && ecm.alternate ? ecm : (struct usb_ecm_info){0};
}

bool usb_ecm_mac(const unsigned char *d,size_t n,uint8_t mac[6])
{
    if (!d || !mac || n!=26 || d[0]!=n || d[1]!=3) { return false; }
    uint8_t value[6]={0},nonzero=0;
    for (unsigned i=0;i<12;++i) {
        unsigned c=d[2+i*2],digit;
        if (d[3+i*2]) { return false; }
        if (c>='0' && c<='9') { digit=c-'0'; }
        else if ((c|32)>='a' && (c|32)<='f') { digit=(c|32)-'a'+10; }
        else { return false; }
        value[i/2]=(uint8_t)(value[i/2]*16+digit);nonzero|=(uint8_t)digit;
    }
    if (!nonzero || (value[0]&1)) { return false; }
    for (unsigned i=0;i<6;++i) { mac[i]=value[i]; }
    return true;
}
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
    struct usb_device_info parsed=*out; parsed.configuration=p[5]; parsed.mass_storage=false;parsed.uas_advertised=false;
    uint8_t in=0,epout=0,interface=0,in_burst=0,out_burst=0;
    uint16_t in_packet=0,out_packet=0;
    bool super=out->speed==4;
    bool candidate=false,have_interface=false; unsigned endpoint_count=0,expected=0;
    bool active=false;
    uint32_t endpoints=0,active_endpoints=0;
    unsigned char interfaces[32]={0}; unsigned interface_count=0;
    for (size_t at=9;at<n;) {
        if (n-at<2 || p[at]<2 || p[at]>n-at) { return false; }
        unsigned size=p[at],type=p[at+1];
        if (type==4) {
            if (size<9 || (have_interface && endpoint_count!=expected)) { return false; }
            if (candidate) { save_interface(&parsed,interface,in,epout,in_packet,out_packet,in_burst,out_burst); }
            have_interface=true;
            active=!p[at+3];
            endpoints=0;
            if (active) {
                unsigned number=p[at+2];
                if (interfaces[number/8]&(1u<<(number%8))) { return false; }
                interfaces[number/8]|=(unsigned char)(1u<<(number%8)); ++interface_count;
            }
            candidate=p[at+3]==0 && p[at+4]==2 && p[at+5]==8 && p[at+6]==6 && p[at+7]==0x50;
            if (p[at+4]==4 && p[at+5]==8 && p[at+6]==6 && p[at+7]==0x62) { parsed.uas_advertised=true; }
            interface=p[at+2]; in=0; epout=0; in_burst=out_burst=0; endpoint_count=0; expected=p[at+4];
        } else if (type==5) {
            if (!have_interface || size<7 || ++endpoint_count>expected || !((p[at+2])&15) || (p[at+2]&0x70)) { return false; }
            unsigned bit=(p[at+2]&15)+((p[at+2]&0x80) ? 16 : 0);
            uint32_t mask=1u<<bit;
            if ((endpoints&mask) || (active && (active_endpoints&mask))) { return false; }
            endpoints|=mask;
            if (active) { active_endpoints|=mask; }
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
    parsed.interfaces=(uint8_t)interface_count;
    parsed.ecm=find_ecm(p,n,super);
    *out=parsed; return true;
}

static bool find_boot_hid(const unsigned char *p,size_t n,unsigned protocol,unsigned minimum,
                          struct usb_boot_keyboard *out)
{
    struct usb_device_info validated={0};
    if (!out || !usb_parse_configuration(p,n,&validated)) { return false; }
    bool boot=false;
    unsigned interface=0,report_bytes=0;
    for (size_t i=9;i<n;i+=p[i]) {
        const unsigned char *d=p+i;
        if (d[1]==4) {
            boot=!d[3] && d[5]==3 && d[6]==1 && d[7]==protocol;
            interface=d[2];report_bytes=0;
        } else if (boot && d[1]==0x21 && d[0]>=9 && d[6]==0x22) {
            report_bytes=le16(d+7);
        } else if (boot && d[1]==5 && (d[2]&0x80) && (d[3]&3)==3 && d[6]) {
            uint16_t packet=le16(d+4);
            if (packet>=minimum && packet<=64) {
                *out=(struct usb_boot_keyboard){interface,d[2],d[6],packet,report_bytes};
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
            *out=(struct usb_boot_keyboard){interface,d[2],d[6],le16(d+4),0};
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

/* Accept only the byte-aligned, unnumbered relative mouse layout understood
 * by the boot decoder, with a fourth signed wheel byte. */
bool usb_mouse_wheel_layout(const unsigned char *p,size_t n)
{
    if (!p || !n) { return false; }
    unsigned page=0,size=0,count=0,bits=0,minimum=0,maximum=0;
    unsigned usages[3],used=0,axes=0,logical_min=0,logical_max=0,depth=0;
    bool buttons=false;
    for (size_t at=0;at<n;) {
        unsigned tag=p[at++],bytes=tag&3,value=0;
        if (tag==0xfe) { return false; }
        if (bytes==3) { bytes=4; }
        if (bytes>n-at) { return false; }
        for (unsigned i=0;i<bytes;++i) { value|=(unsigned)p[at++]<<(8*i); }
        switch (tag&0xfc) {
        case 0x04:page=value;break;
        case 0x14:logical_min=value;break;
        case 0x24:logical_max=value;break;
        case 0x74:size=value;break;
        case 0x94:count=value;break;
        case 0x84:case 0xa4:case 0xb4:return false; /* report IDs and global stack */
        case 0x08:if (used==3) { return false; } usages[used++]=value;break;
        case 0x18:minimum=value;break;
        case 0x28:maximum=value;break;
        case 0x80:
            if (!size || size>8 || !count || count>8 || size*count>32-bits) { return false; }
            if (value&1) {
                if (!buttons || bits+size*count>8) { return false; }
            } else if (!bits && page==9 && size==1 && minimum==1 && maximum==count &&
                       count>=3 && (value&7)==2) {
                buttons=true;
            } else if (bits>=8 && page==1 && size==8 && used==count && (value&7)==6 &&
                       (logical_min==0x80 || logical_min==0x81) && logical_max==0x7f) {
                for (unsigned i=0;i<count;++i) {
                    static const unsigned expected[]={0x30,0x31,0x38};
                    if (axes>=3 || usages[i]!=expected[axes++]) { return false; }
                }
            } else { return false; }
            bits+=size*count;
            used=minimum=maximum=0;break;
        case 0xa0:
            if (++depth>8) { return false; }
            used=minimum=maximum=0;break;
        case 0xc0:
            if (!depth) { return false; }
            --depth;used=minimum=maximum=0;break;
        default:break;
        }
    }
    return !depth && buttons && bits==32 && axes==3;
}
