/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "nand.h"
#include <string.h>

enum { IDLE, ID_ADDR, ID_DATA, PARAM_ADDR, PARAM_DATA, READ_ADDR, READ_DATA,
       PROGRAM_ADDR, PROGRAM_DATA, ERASE_ADDR, READ_COLUMN, WRITE_COLUMN };
static uint32_t le16(const uint8_t *p) { return (uint32_t)p[0]|(uint32_t)p[1]<<8; }
static uint32_t le32(const uint8_t *p)
{ return le16(p)|le16(p+2)<<16; }
static int power2(uint32_t n) { return n && !(n&(n-1u)); }
uint16_t nand_onfi_crc(const uint8_t *p, uint32_t n)
{
    uint32_t crc=0x4f4eu, i;
    while (n--) {
        crc^=(uint32_t)*p++<<8;
        for (i=0;i<8;i++) crc=((crc<<1)^((crc&0x8000u)?0x8005u:0u))&65535u;
    }
    return (uint16_t)crc;
}
static enum NandResult cap(Nand *s, enum NandCapability why)
{
    if (!s->barrier) {
        s->barrier=(uint32_t)why;
        if (s->ops.diagnostic) s->ops.diagnostic(s->opaque,why);
    }
    return NAND_CAPABILITY;
}
static void clean_protocol(Nand *s)
{
    s->state=IDLE; s->saved_state=IDLE; s->addresses=0; s->column=0;
    s->busy=0; s->issued=0; s->resetting=0; s->failed=0;
    s->status_selected=0; s->cache_valid=0; s->staged=0; s->pending=0;
    s->barrier=0;
}
int nand_init(Nand *s, const NandConfig *c, const NandOps *ops, void *opaque)
{
    uint32_t i, raw;
    uint64_t pages;
    if (!s || !c || !ops || !ops->begin || !ops->poll) return 0;
    if (!power2(c->data_bytes) || c->data_bytes<512 || c->data_bytes>8192 ||
        !c->oob_bytes || c->oob_bytes>1024 ||
        !power2(c->pages_per_block) || c->pages_per_block<32 ||
        c->pages_per_block>256 || !c->blocks ||
        c->column_cycles<1 || c->column_cycles>2 ||
        c->row_cycles<1 || c->row_cycles>4 ||
        !c->programs_per_page || c->programs_per_page>255 ||
        c->id_bytes<2 || c->id_bytes>sizeof(c->id)) return 0;
    raw=c->data_bytes+c->oob_bytes;
    pages=(uint64_t)c->pages_per_block*c->blocks;
    if (raw>NAND_MAX_PAGE || raw>(UINT64_C(1)<<(8*c->column_cycles)) ||
        pages>(UINT64_C(1)<<(8*c->row_cycles)) || pages>UINT64_MAX/raw) return 0;
    for (i=0;i<3;i++) {
        const uint8_t *p=c->parameters+i*256;
        if (memcmp(p,"ONFI",4) || !(le16(p+4)&0x1eu) || (le16(p+4)&~0x1eu) ||
            le16(p+6)!=4 || le16(p+8) || /* x8, single LUN, nonsequential */
            le32(p+80)!=c->data_bytes || le16(p+84)!=c->oob_bytes ||
            le32(p+92)!=c->pages_per_block || le32(p+96)!=c->blocks ||
            p[100]!=1 || p[101]!=(c->column_cycles<<4|c->row_cycles) ||
            p[102]!=1 || p[110]!=c->programs_per_page || p[112]>40 ||
            p[64]!=c->id[0] || le16(p+129)!=1 ||
            nand_onfi_crc(p,254)!=le16(p+254)) return 0;
    }
    memset(s,0,sizeof(*s)); s->config=*c; s->ops=*ops; s->opaque=opaque;
    s->pages=pages; s->bytes=pages*raw; s->raw_bytes=raw;
    s->epoch=1; s->protected=1; clean_protocol(s);
    return 1;
}
uint32_t nand_ready(const Nand *s) { return !s->busy && !s->barrier; }
uint32_t nand_quiescent(const Nand *s) { return !s->pending && !s->busy; }
void nand_write_protect(Nand *s, uint32_t value) { s->protected=!!value; }
enum NandResult nand_reset(Nand *s)
{
    ++s->epoch;
    if (s->pending && s->issued) {
        /* Never overwrite a buffer still borrowed by an issued operation. */
        s->resetting=1; s->busy=1; s->barrier=0; s->status_selected=0;
        return NAND_WAIT;
    }
    clean_protocol(s); return NAND_OK;
}
static enum NandResult submit(Nand *s, enum NandIoKind kind, uint64_t off,
                              uint64_t length, uint32_t next)
{
    if (off>s->bytes || length>s->bytes-off) return cap(s,NAND_CAP_ADDRESS);
    if (s->next_token==UINT64_MAX) return cap(s,NAND_CAP_TOKEN);
    s->request=(NandRequest){++s->next_token,off,length,kind,
        kind==NAND_READ?s->page:0,kind==NAND_PROGRAM_AND?s->page:0,
        s->config.programs_per_page};
    s->ready_after=next; s->pending=1; s->issued=0; s->busy=1; s->failed=0;
    return NAND_OK;
}
enum NandResult nand_poll(Nand *s)
{
    enum NandIoResult result;
    if (!s->pending) return s->barrier?NAND_CAPABILITY:NAND_OK;
    if (!s->issued) {
        s->issued=1;
        result=s->ops.begin(s->opaque,&s->request);
    } else result=s->ops.poll(s->opaque,s->request.token,s->resetting);
    if (result==NAND_IO_PENDING) return NAND_WAIT;
    s->settled_token=s->request.token; s->settled_result=result;
    if (s->resetting) {
        uint32_t selected=s->status_selected;
        if (result<NAND_IO_DONE || result>NAND_IO_PROGRAM_LIMIT)
            return cap(s,NAND_CAP_IO_PROTOCOL);
        clean_protocol(s);
        /* A host STATUS command issued while reset drains remains selected. */
        s->status_selected=selected;
        return NAND_OK;
    }
    s->pending=0; s->issued=0; s->busy=0;
    if (result==NAND_IO_UNSUPPORTED) return cap(s,NAND_CAP_BACKEND);
    if (result==NAND_IO_PROGRAM_LIMIT) return cap(s,NAND_CAP_PROGRAM_POLICY);
    if (result!=NAND_IO_DONE && result!=NAND_IO_FAILED)
        return cap(s,NAND_CAP_IO_PROTOCOL);
    s->state=s->ready_after;
    if (result==NAND_IO_FAILED) {
        s->failed=(s->request.kind!=NAND_READ);
        s->cache_valid=0; s->staged=0; s->state=IDLE;
        return NAND_IO_ERROR;
    }
    if (s->request.kind==NAND_READ) s->cache_valid=1;
    else { s->cache_valid=0; s->staged=0; }
    return NAND_OK;
}
static uint64_t address_value(const uint8_t *p, uint32_t n)
{
    uint64_t v=0; uint32_t i;
    for (i=0;i<n;i++) v|=(uint64_t)p[i]<<(8*i);
    return v;
}
static enum NandResult decode_page(Nand *s)
{
    uint32_t c=s->config.column_cycles;
    if (s->addresses!=c+s->config.row_cycles) return cap(s,NAND_CAP_ADDRESS);
    s->column=(uint32_t)address_value(s->address,c);
    s->row=address_value(s->address+c,s->config.row_cycles);
    if (s->column>=s->raw_bytes || s->row>=s->pages) return cap(s,NAND_CAP_ADDRESS);
    return NAND_OK;
}
enum NandResult nand_command(Nand *s, uint8_t command)
{
    uint64_t row;
    if (command==0xff) { (void)nand_reset(s); return NAND_OK; }
    if (s->barrier) return NAND_CAPABILITY;
    if (command==0x70) { s->status_selected=1; return NAND_OK; }
    if (s->busy) return cap(s,NAND_CAP_SEQUENCE);
    if (command==0x00 && s->status_selected &&
        (s->state==READ_DATA || s->state==PARAM_DATA)) {
        s->status_selected=0; return NAND_OK;
    }
    s->status_selected=0;
    if ((s->state==PROGRAM_ADDR) ||
        (s->state==PROGRAM_DATA && command!=0x85 && command!=0x10) ||
        (s->state==READ_ADDR && command!=0x30) ||
        (s->state==ERASE_ADDR && command!=0xd0) ||
        (s->state==READ_COLUMN && command!=0xe0) ||
        s->state==WRITE_COLUMN || s->state==ID_ADDR || s->state==PARAM_ADDR)
        return cap(s,NAND_CAP_SEQUENCE);
    switch (command) {
    case 0x90: s->state=ID_ADDR; s->addresses=0; s->column=0; break;
    case 0xec: s->state=PARAM_ADDR; s->addresses=0; s->column=0; break;
    case 0x00: s->state=READ_ADDR; s->addresses=0; s->cache_valid=0; break;
    case 0x30:
        if (s->state!=READ_ADDR) return cap(s,NAND_CAP_SEQUENCE);
        if (decode_page(s)!=NAND_OK) return NAND_CAPABILITY;
        return submit(s,NAND_READ,s->row*s->raw_bytes,s->raw_bytes,READ_DATA);
    case 0x05:
        if (!s->cache_valid || s->state!=READ_DATA) return cap(s,NAND_CAP_SEQUENCE);
        s->state=READ_COLUMN; s->addresses=0; break;
    case 0xe0:
        if (s->state!=READ_COLUMN || s->addresses!=s->config.column_cycles)
            return cap(s,NAND_CAP_SEQUENCE);
        s->column=(uint32_t)address_value(s->address,s->addresses);
        if (s->column>=s->raw_bytes) return cap(s,NAND_CAP_ADDRESS);
        s->state=READ_DATA; break;
    case 0x80:
        s->state=PROGRAM_ADDR; s->addresses=0; s->staged=0; s->cache_valid=0;
        memset(s->page,255,s->raw_bytes); break;
    case 0x85:
        if (s->state!=PROGRAM_DATA) return cap(s,NAND_CAP_SEQUENCE);
        s->state=WRITE_COLUMN; s->addresses=0; break;
    case 0x10:
        if (s->state!=PROGRAM_DATA || !s->staged) return cap(s,NAND_CAP_SEQUENCE);
        if (s->protected) { s->failed=1; s->state=IDLE; s->staged=0; return NAND_OK; }
        return submit(s,NAND_PROGRAM_AND,s->row*s->raw_bytes,s->raw_bytes,IDLE);
    case 0x60: s->state=ERASE_ADDR; s->addresses=0; break;
    case 0xd0:
        if (s->state!=ERASE_ADDR || s->addresses!=s->config.row_cycles)
            return cap(s,NAND_CAP_SEQUENCE);
        row=address_value(s->address,s->addresses);
        if (row>=s->pages) return cap(s,NAND_CAP_ADDRESS);
        if (s->protected) { s->failed=1; s->state=IDLE; return NAND_OK; }
        row-=row%s->config.pages_per_block;
        return submit(s,NAND_ERASE,row*s->raw_bytes,
                      (uint64_t)s->config.pages_per_block*s->raw_bytes,IDLE);
    default: return cap(s,NAND_CAP_COMMAND);
    }
    return NAND_OK;
}
enum NandResult nand_address(Nand *s, uint8_t value)
{
    uint32_t expected;
    if (s->barrier) return NAND_CAPABILITY;
    if (s->busy || s->status_selected) return cap(s,NAND_CAP_SEQUENCE);
    switch (s->state) {
    case ID_ADDR:
        if (value!=0 && value!=0x20) return cap(s,NAND_CAP_ADDRESS);
        s->address[0]=value; s->addresses=1; s->state=ID_DATA; return NAND_OK;
    case PARAM_ADDR:
        if (value) return cap(s,NAND_CAP_ADDRESS);
        s->addresses=1; s->state=PARAM_DATA; return NAND_OK;
    case READ_ADDR: case PROGRAM_ADDR:
        expected=s->config.column_cycles+s->config.row_cycles; break;
    case ERASE_ADDR: expected=s->config.row_cycles; break;
    case READ_COLUMN: case WRITE_COLUMN: expected=s->config.column_cycles; break;
    default: return cap(s,NAND_CAP_SEQUENCE);
    }
    if (s->addresses>=expected) return cap(s,NAND_CAP_ADDRESS);
    s->address[s->addresses++]=value;
    if (s->addresses==expected && s->state==PROGRAM_ADDR) {
        if (decode_page(s)!=NAND_OK) return NAND_CAPABILITY;
        s->state=PROGRAM_DATA;
    } else if (s->addresses==expected && s->state==WRITE_COLUMN) {
        s->column=(uint32_t)address_value(s->address,s->addresses);
        if (s->column>=s->raw_bytes) return cap(s,NAND_CAP_ADDRESS);
        s->state=PROGRAM_DATA;
    }
    return NAND_OK;
}
enum NandResult nand_read_data(Nand *s, uint8_t *out, uint32_t n)
{
    const uint8_t *src; uint32_t length;
    static const uint8_t signature[4]={'O','N','F','I'};
    if (s->barrier) return NAND_CAPABILITY;
    if (!n || !out) return cap(s,NAND_CAP_SEQUENCE);
    if (s->status_selected) {
        memset(out,(s->protected?0:128)|(s->busy?0:96)|(s->failed?1:0),n);
        return NAND_OK;
    }
    if (s->busy) return NAND_WAIT;
    switch (s->state) {
    case ID_DATA:
        src=s->address[0]?signature:s->config.id;
        length=s->address[0]?4:s->config.id_bytes; break;
    case PARAM_DATA: src=s->config.parameters; length=NAND_PARAMETER_BYTES; break;
    case READ_DATA:
        if (!s->cache_valid) return cap(s,NAND_CAP_SEQUENCE);
        src=s->page; length=s->raw_bytes; break;
    default: return cap(s,NAND_CAP_SEQUENCE);
    }
    if (s->column>length || n>length-s->column) return cap(s,NAND_CAP_ADDRESS);
    memcpy(out,src+s->column,n); s->column+=n; return NAND_OK;
}
enum NandResult nand_write_data(Nand *s, const uint8_t *data, uint32_t n)
{
    if (s->barrier) return NAND_CAPABILITY;
    if (s->busy) return NAND_WAIT;
    if (s->state!=PROGRAM_DATA || s->status_selected || !n || !data)
        return cap(s,NAND_CAP_SEQUENCE);
    if (s->column>s->raw_bytes || n>s->raw_bytes-s->column) return cap(s,NAND_CAP_ADDRESS);
    memcpy(s->page+s->column,data,n); s->column+=n; s->staged=1; return NAND_OK;
}
