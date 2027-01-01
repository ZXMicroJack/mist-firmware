/*
 * mra_file.c
 * Minimal MRA (MiSTer ROM Archive) parser/handler for mist-firmware
 *
 * Minimal first-principles XML parser for MRA subset.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>

#include "debug.h"
#include <stdio.h>
#include "fat_compat.h"
#include "data_io.h"
#include "spi.h"
#include "user_io.h"
#include "mra_file.h"
#include "zip.h"

/* ---- limits ---- */
#define MRA_MAX_RBF        33
#define MRA_MAX_NAME       65
#define MRA_MAX_SETNAME    33
#define MRA_MAX_BUTTONS    128
#define MRA_MAX_CONF       512
#define MRA_MAX_ZIP        64
#define MRA_MAX_PARTS      64
#define MRA_MAX_PATCHES    16
#define MRA_MAX_PATCH_DATA 256
#define MRA_MAX_ROMS       4
#define MRA_MAX_PART_DATA  512
#define MRA_MAX_INTERLEAVE 8

typedef struct {
	char name[64];
	char zip[MRA_MAX_ZIP];
	uint32_t crc;
	int has_crc;
	uint32_t offset;
	uint32_t length;
	int has_offset;
	int has_length;
	uint32_t repeat;
	char map[9];
	int has_map;
	unsigned char data[MRA_MAX_PART_DATA];
	int data_len;
	int is_inline;
	int interleave_idx; /* -1 if not in interleave */
} mra_part_t;

typedef struct {
	uint32_t offset;
	unsigned char data[MRA_MAX_PATCH_DATA];
	int data_len;
} mra_patch_t;

typedef struct {
	int output_width;
	int part_start;
	int part_count;
} mra_interleave_t;

typedef struct { char type; int idx; } mra_seq_t; /* 'P'=part, 'I'=interleave */

typedef struct {
	int index;
	int present;
	char zip[MRA_MAX_ZIP];
	char md5[33];
	uint32_t address;
	int has_address;
	mra_part_t parts[MRA_MAX_PARTS];
	int part_count;
	mra_patch_t patches[MRA_MAX_PATCHES];
	int patch_count;
	mra_interleave_t interleaves[MRA_MAX_INTERLEAVE];
	int interleave_count;
	mra_seq_t seq[96];
	int seq_count;
} mra_rom_t;

typedef struct {
	char rbf[MRA_MAX_RBF];
	char name[MRA_MAX_NAME];
	char setname[MRA_MAX_SETNAME];
	char buttons[MRA_MAX_BUTTONS];
	char conf[MRA_MAX_CONF];
	int conf_ptr;
	uint64_t conf_default;
	mra_rom_t roms[MRA_MAX_ROMS];
	int rom_count;
	int nvram_index;
	int nvram_size;
	int has_nvram;
} mra_t;

static mra_t mra;
static int mra_loaded = 0;

/* ---- zip.c integration (zip.c compiled/linked in) ---- */
extern int ZIP_Extract(const char *filename);
extern int ZIP_ExtractEx(const char *filename, uint32_t want_crc, int has_want_crc);

static FIL *g_zip_fil = NULL;
static int (*g_zip_write_cb)(const uint8_t *buf, uint32_t len, void *ctx);
static void *g_zip_write_ctx = NULL;
static int g_zip_write_err = 0;

void FILE_Read(uint32_t block_number, uint8_t *buff)
{
	UINT br = 0;
	if (!g_zip_fil) { memset(buff, 0, 512); return; }
	if (f_lseek(g_zip_fil, (FSIZE_t)block_number * 512) != FR_OK) { memset(buff, 0, 512); return; }
	if (f_read(g_zip_fil, buff, 512, &br) != FR_OK) { memset(buff, 0, 512); return; }
	if (br < 512) memset(buff + br, 0, 512 - br);
}

void ZIP_WriteCallback(const uint8_t *buffer, uint32_t length)
{
	if (!g_zip_write_cb) return;
	if (g_zip_write_err) return;
	if (g_zip_write_cb(buffer, length, g_zip_write_ctx) != 0) g_zip_write_err = 1;
}

/* ---- helpers ---- */
static void mra_strlcpy(char *dst, const char *src, int maxlen)
{
	int i = 0;
	if (!dst || maxlen <= 0) return;
	if (!src) { dst[0] = 0; return; }
	while (src[i] && i < maxlen - 1) { dst[i] = src[i]; i++; }
	dst[i] = 0;
}

static int mra_stricmp(const char *a, const char *b)
{
	unsigned char ca, cb;
	if (!a || !b) return (a == b) ? 0 : 1;
	while (*a && *b) {
		ca = (unsigned char)*a++; cb = (unsigned char)*b++;
		if (tolower(ca) != tolower(cb)) return tolower(ca) - tolower(cb);
	}
	return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static uint32_t mra_parse_uint(const char *s)
{
	char *end = NULL;
	uint32_t v;
	if (!s) return 0;
	while (*s == ' ' || *s == '\t') s++;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) v = strtoul(s + 2, &end, 16);
	else v = strtoul(s, &end, 0);
	(void)end;
	return v;
}

static uint64_t mra_parse_uint64(const char *s)
{
	if (!s) return 0;
	while (*s == ' ' || *s == '\t') s++;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) return strtoull(s + 2, NULL, 16);
	return strtoull(s, NULL, 0);
}

static int hex_val(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static int mra_parse_hex_bytes(const char *text, unsigned char *out, int maxlen)
{
	int len = 0, hi = -1;
	const char *p = text;
	if (!text) return 0;
	while (*p && len < maxlen) {
		int v = hex_val(*p);
		if (v >= 0) {
			if (hi < 0) hi = v;
			else { out[len++] = (unsigned char)((hi << 4) | v); hi = -1; }
		}
		p++;
	}
	return len;
}

static void mra_trim(char *s)
{
	char *p = s, *e;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
	if (p != s) memmove(s, p, strlen(p) + 1);
	e = s + strlen(s);
	while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) e--;
	*e = 0;
}

/* ---- minimal XML parser ---- */
typedef struct { const char *p; const char *end; } xmlc_t;

typedef struct { char name[32]; char value[256]; } xml_attr_t;

static void x_skip_ws(xmlc_t *c) { while (c->p < c->end && (*c->p==' '||*c->p=='\t'||*c->p=='\r'||*c->p=='\n')) c->p++; }
static int x_starts(xmlc_t *c, const char *s) { int n=strlen(s); return (c->p+n<=c->end) && memcmp(c->p,s,n)==0; }

static int x_skip_comment(xmlc_t *c)
{
	const char *q;
	if (!x_starts(c, "<!--")) return 0;
	q = c->p + 4;
	while (q + 2 < c->end) { if (q[0]=='-'&&q[1]=='-'&&q[2]=='>') { c->p=q+3; return 1; } q++; }
	c->p = c->end;
	return 1;
}

static int x_read_name(xmlc_t *c, char *name, int maxlen)
{
	int i=0;
	while (c->p < c->end) {
		char ch=*c->p;
		if (isalnum((unsigned char)ch)||ch=='_'||ch=='-'||ch==':'||ch=='.') { if (i<maxlen-1) name[i++]=ch; c->p++; }
		else break;
	}
	name[i]=0; return i;
}

static int x_read_attr_value(xmlc_t *c, char *val, int maxlen)
{
	char q; int i=0;
	if (c->p>=c->end) return 0;
	q=*c->p; if (q!='"'&&q!='\'') return 0;
	c->p++;
	while (c->p < c->end && *c->p != q) { if (i<maxlen-1) val[i++]=*c->p; c->p++; }
	val[i]=0; if (c->p < c->end) c->p++;
	return 1;
}

static int x_parse_attrs(xmlc_t *c, xml_attr_t *attrs, int max_attrs, int *self_close)
{
	int n=0; *self_close=0;
	while (c->p < c->end) {
		x_skip_ws(c);
		if (c->p>=c->end) break;
		if (*c->p=='>') { c->p++; return n; }
		if (*c->p=='/' && c->p+1<c->end && c->p[1]=='>') { c->p+=2; *self_close=1; return n; }
		{
			char tn[32], tv[256];
			xml_attr_t *a = (n<max_attrs)?&attrs[n]:NULL;
			x_read_name(c, tn, sizeof(tn));
			x_skip_ws(c);
			tv[0]=0;
			if (c->p < c->end && *c->p=='=') { c->p++; x_skip_ws(c); x_read_attr_value(c, tv, sizeof(tv)); }
			if (tn[0] && a) { mra_strlcpy(a->name, tn, sizeof(a->name)); mra_strlcpy(a->value, tv, sizeof(a->value)); n++; }
		}
	}
	return n;
}

static const char *x_attr(xml_attr_t *attrs, int n, const char *name)
{
	int i; for (i=0;i<n;i++) if (!mra_stricmp(attrs[i].name,name)) return attrs[i].value; return NULL;
}

static void x_read_text(xmlc_t *c, char *out, int maxlen)
{
	int i=0;
	while (c->p < c->end && *c->p != '<') { if (i<maxlen-1) out[i++]=*c->p; c->p++; }
	out[i]=0;
}

static void x_skip_to_close(xmlc_t *c, const char *tag)
{
	/* Assumes current pos is after open tag; skips nested same-tag elements conservatively */
	char name[64]; xml_attr_t attrs[4]; int sc; int depth=1;
	while (c->p < c->end && depth>0) {
		if (*c->p != '<') { c->p++; continue; }
		if (x_starts(c,"<!--")) { x_skip_comment(c); continue; }
		if (c->p+1<c->end && c->p[1]=='/') {
			c->p+=2; x_read_name(c,name,sizeof(name));
			while(c->p<c->end && *c->p!='>') c->p++; if(c->p<c->end) c->p++;
			if(!mra_stricmp(name,tag)) depth--; else if(depth>0) depth--; /* be tolerant */
			continue;
		}
		c->p++; x_read_name(c,name,sizeof(name)); x_parse_attrs(c,attrs,4,&sc);
		if(!sc) {
			if(!mra_stricmp(name,tag)) depth++;
		}
	}
}

/* ---- MRA parse/build ---- */
static mra_rom_t *mra_get_rom(int index, int create)
{
	int i;
	for (i=0;i<mra.rom_count;i++) if (mra.roms[i].index==index) return &mra.roms[i];
	if (!create || mra.rom_count>=MRA_MAX_ROMS) return NULL;
	i=mra.rom_count++; memset(&mra.roms[i],0,sizeof(mra_rom_t));
	mra.roms[i].index=index; mra.roms[i].present=1;
	return &mra.roms[i];
}

void mra_reset(void)
{
	memset(&mra,0,sizeof(mra));
	mra.nvram_index=-1;
	mra_loaded = 0;
}

static int parse_part(xmlc_t *c, mra_rom_t *rom, int interleave_idx)
{
	xml_attr_t attrs[12]; int sc, nattr; char text[MRA_MAX_PART_DATA*2+16];
	mra_part_t *p;
	if (!rom || rom->part_count>=MRA_MAX_PARTS) { x_skip_to_close(c,"part"); return -1; }
	p = &rom->parts[rom->part_count];
	memset(p,0,sizeof(*p));
	p->interleave_idx = interleave_idx;
	nattr = x_parse_attrs(c, attrs, 12, &sc);
	{
		const char *v;
		v=x_attr(attrs,nattr,"name"); if(v) mra_strlcpy(p->name,v,sizeof(p->name));
		v=x_attr(attrs,nattr,"zip"); if(v) mra_strlcpy(p->zip,v,sizeof(p->zip));
		v=x_attr(attrs,nattr,"crc"); if(v){ p->crc=strtoul(v,NULL,16); p->has_crc=1; }
		v=x_attr(attrs,nattr,"offset"); if(v){ p->offset=mra_parse_uint(v); p->has_offset=1; }
		v=x_attr(attrs,nattr,"length"); if(v){ p->length=mra_parse_uint(v); p->has_length=1; }
		v=x_attr(attrs,nattr,"repeat"); if(v){ p->repeat=mra_parse_uint(v); }
		v=x_attr(attrs,nattr,"map"); if(v){ mra_strlcpy(p->map,v,sizeof(p->map)); p->has_map=1; }
	}
	if (sc) { rom->part_count++; return 0; }
	x_read_text(c, text, sizeof(text));
	mra_trim(text);
	if (text[0]) {
		p->is_inline = 1;
		p->data_len = mra_parse_hex_bytes(text, p->data, MRA_MAX_PART_DATA);
	}
	/* consume </part> */
	if (x_starts(c,"</")) {
		char tn[32]; c->p+=2; x_read_name(c,tn,sizeof(tn)); while(c->p<c->end&&*c->p!='>') c->p++; if(c->p<c->end) c->p++;
	}
	rom->part_count++;
	return 0;
}

static int parse_patch(xmlc_t *c, mra_rom_t *rom)
{
	xml_attr_t attrs[8]; int sc, nattr; char text[MRA_MAX_PATCH_DATA*2+16];
	mra_patch_t *p;
	if (!rom || rom->patch_count>=MRA_MAX_PATCHES) { x_skip_to_close(c,"patch"); return -1; }
	p = &rom->patches[rom->patch_count++]; memset(p,0,sizeof(*p));
	nattr = x_parse_attrs(c, attrs, 8, &sc);
	{ const char *v=x_attr(attrs,nattr,"offset"); if(v) p->offset=mra_parse_uint(v); }
	if (sc) return 0;
	x_read_text(c, text, sizeof(text));
	p->data_len = mra_parse_hex_bytes(text, p->data, MRA_MAX_PATCH_DATA);
	if (x_starts(c,"</")) { char tn[32]; c->p+=2; x_read_name(c,tn,sizeof(tn)); while(c->p<c->end&&*c->p!='>') c->p++; if(c->p<c->end) c->p++; }
	return 0;
}

static int parse_interleave(xmlc_t *c, mra_rom_t *rom)
{
	xml_attr_t attrs[8]; int sc, nattr; int il_idx;
	mra_interleave_t *il;
	if (!rom || rom->interleave_count>=MRA_MAX_INTERLEAVE) { x_skip_to_close(c,"interleave"); return -1; }
	il_idx = rom->interleave_count++;
	il = &rom->interleaves[il_idx]; memset(il,0,sizeof(*il)); il->output_width=16; il->part_start=rom->part_count;
	nattr = x_parse_attrs(c, attrs, 8, &sc);
	{ const char *v=x_attr(attrs,nattr,"output"); if(v) il->output_width=atoi(v); }
	if (sc) { il->part_count=0; return 0; }

	while (c->p < c->end) {
		char tag[32]; xml_attr_t a2[4]; int sc2, na2;
		if (*c->p!='<') { c->p++; continue; }
		if (x_starts(c,"<!--")) { x_skip_comment(c); continue; }
		if (x_starts(c,"</")) {
			c->p+=2; x_read_name(c,tag,sizeof(tag)); while(c->p<c->end&&*c->p!='>') c->p++; if(c->p<c->end) c->p++;
			if(!mra_stricmp(tag,"interleave")) break;
			continue;
		}
		c->p++; x_read_name(c,tag,sizeof(tag));
		if(!mra_stricmp(tag,"part")) {
			/* backtrack: parse_part expects cursor at attrs already read? No - easier: fake by re-parsing */
			/* We consumed tag name; parse attrs and handle */
			{
				mra_part_t *p; char text[MRA_MAX_PART_DATA*2+16];
				if (rom->part_count>=MRA_MAX_PARTS) { x_skip_to_close(c,"part"); continue; }
				p=&rom->parts[rom->part_count]; memset(p,0,sizeof(*p)); p->interleave_idx=il_idx;
				na2=x_parse_attrs(c,a2,4,&sc2);
				{ const char *v;
					v=x_attr(a2,na2,"name"); if(v)mra_strlcpy(p->name,v,sizeof(p->name));
					v=x_attr(a2,na2,"zip"); if(v)mra_strlcpy(p->zip,v,sizeof(p->zip));
					v=x_attr(a2,na2,"crc"); if(v){p->crc=strtoul(v,NULL,16);p->has_crc=1;}
					v=x_attr(a2,na2,"offset"); if(v){p->offset=mra_parse_uint(v);p->has_offset=1;}
					v=x_attr(a2,na2,"length"); if(v){p->length=mra_parse_uint(v);p->has_length=1;}
					v=x_attr(a2,na2,"repeat"); if(v){p->repeat=mra_parse_uint(v);} 
					v=x_attr(a2,na2,"map"); if(v){mra_strlcpy(p->map,v,sizeof(p->map));p->has_map=1;}
				}
				if(!sc2){ x_read_text(c,text,sizeof(text)); mra_trim(text); if(text[0]){p->is_inline=1; p->data_len=mra_parse_hex_bytes(text,p->data,MRA_MAX_PART_DATA);} if(x_starts(c,"</")){char tn[32];c->p+=2;x_read_name(c,tn,sizeof(tn));while(c->p<c->end&&*c->p!='>')c->p++;if(c->p<c->end)c->p++;} }
				rom->part_count++;
			}
		} else {
			na2=x_parse_attrs(c,a2,4,&sc2); (void)na2;
			if(!sc2) x_skip_to_close(c,tag);
		}
	}
	il->part_count = rom->part_count - il->part_start;
	return 0;
}

static int parse_rom(xmlc_t *c, xml_attr_t *attrs, int nattr, int self_close)
{
	const char *v; int index=0; mra_rom_t *rom;
	v=x_attr(attrs,nattr,"index"); if(v) index=atoi(v);
	rom = mra_get_rom(index, 1);
	if (!rom) { if(!self_close) x_skip_to_close(c,"rom"); return -1; }
	v=x_attr(attrs,nattr,"zip"); if(v) mra_strlcpy(rom->zip,v,sizeof(rom->zip));
	v=x_attr(attrs,nattr,"md5"); if(v) mra_strlcpy(rom->md5,v,sizeof(rom->md5));
	v=x_attr(attrs,nattr,"address"); if(v){ rom->address=mra_parse_uint(v); rom->has_address=1; }
	if (self_close) return 0;

	while (c->p < c->end) {
		char tag[32]; xml_attr_t a2[12]; int sc2, na2;
		if (*c->p!='<') { c->p++; continue; }
		if (x_starts(c,"<!--")) { x_skip_comment(c); continue; }
		if (x_starts(c,"</")) {
			c->p+=2; x_read_name(c,tag,sizeof(tag)); while(c->p<c->end&&*c->p!='>') c->p++; if(c->p<c->end) c->p++;
			if(!mra_stricmp(tag,"rom")) break;
			continue;
		}
		c->p++; x_read_name(c,tag,sizeof(tag));
		if (!mra_stricmp(tag,"part")) {
			/* parse_part style but attrs not yet read */
			mra_part_t *p; char text[MRA_MAX_PART_DATA*2+16];
			int pidx;
			if (rom->part_count>=MRA_MAX_PARTS) { x_skip_to_close(c,"part"); continue; }
			pidx = rom->part_count;
			p=&rom->parts[rom->part_count]; memset(p,0,sizeof(*p)); p->interleave_idx=-1;
			na2=x_parse_attrs(c,a2,12,&sc2);
			{ const char *vv;
				vv=x_attr(a2,na2,"name"); if(vv)mra_strlcpy(p->name,vv,sizeof(p->name));
				vv=x_attr(a2,na2,"zip"); if(vv)mra_strlcpy(p->zip,vv,sizeof(p->zip));
				vv=x_attr(a2,na2,"crc"); if(vv){p->crc=strtoul(vv,NULL,16);p->has_crc=1;}
				vv=x_attr(a2,na2,"offset"); if(vv){p->offset=mra_parse_uint(vv);p->has_offset=1;}
				vv=x_attr(a2,na2,"length"); if(vv){p->length=mra_parse_uint(vv);p->has_length=1;}
				vv=x_attr(a2,na2,"repeat"); if(vv){p->repeat=mra_parse_uint(vv);}
				vv=x_attr(a2,na2,"map"); if(vv){mra_strlcpy(p->map,vv,sizeof(p->map));p->has_map=1;}
			}
			if(!sc2){ x_read_text(c,text,sizeof(text)); mra_trim(text); if(text[0]){p->is_inline=1; p->data_len=mra_parse_hex_bytes(text,p->data,MRA_MAX_PART_DATA);} if(x_starts(c,"</")){char tn[32];c->p+=2;x_read_name(c,tn,sizeof(tn));while(c->p<c->end&&*c->p!='>')c->p++;if(c->p<c->end)c->p++;} }
			rom->part_count++;
			if (rom->seq_count < (int)(sizeof(rom->seq)/sizeof(rom->seq[0]))) { rom->seq[rom->seq_count].type='P'; rom->seq[rom->seq_count].idx=pidx; rom->seq_count++; }
		} else if (!mra_stricmp(tag,"interleave")) {
			/* back up tag parse: parse_interleave expects to read attrs itself? wrote it that way; adapt by handling here */
			/* easiest: reconstruct by passing cursor positioned at attrs start - we are already after name; call helper that takes cursor at attrs */
			/* Rework: parse_interleave2 reads attrs from current pos */
			{
				xml_attr_t ia[8]; int isc, ina; mra_interleave_t *il; int il_idx;
				if (rom->interleave_count>=MRA_MAX_INTERLEAVE) { x_skip_to_close(c,"interleave"); continue; }
				il_idx=rom->interleave_count++; il=&rom->interleaves[il_idx]; memset(il,0,sizeof(*il)); il->output_width=16; il->part_start=rom->part_count; il->part_count=0;
				ina=x_parse_attrs(c,ia,8,&isc); {const char *vv=x_attr(ia,ina,"output"); if(vv) il->output_width=atoi(vv);} 
				if(!isc) {
					while(c->p<c->end){ char tg[32]; xml_attr_t pa[12]; int psc,pna; if(*c->p!='<'){c->p++;continue;} if(x_starts(c,"<!--")){x_skip_comment(c);continue;} if(x_starts(c,"</")){c->p+=2;x_read_name(c,tg,sizeof(tg));while(c->p<c->end&&*c->p!='>')c->p++;if(c->p<c->end)c->p++; if(!mra_stricmp(tg,"interleave")) break; continue;}
						c->p++; x_read_name(c,tg,sizeof(tg));
						if(!mra_stricmp(tg,"part")){ mra_part_t *p; char text[MRA_MAX_PART_DATA*2+16]; if(rom->part_count>=MRA_MAX_PARTS){x_skip_to_close(c,"part");continue;} p=&rom->parts[rom->part_count]; memset(p,0,sizeof(*p)); p->interleave_idx=il_idx; pna=x_parse_attrs(c,pa,12,&psc); {const char *vvv; vvv=x_attr(pa,pna,"name");if(vvv)mra_strlcpy(p->name,vvv,sizeof(p->name)); vvv=x_attr(pa,pna,"zip");if(vvv)mra_strlcpy(p->zip,vvv,sizeof(p->zip)); vvv=x_attr(pa,pna,"crc");if(vvv){p->crc=strtoul(vvv,NULL,16);p->has_crc=1;} vvv=x_attr(pa,pna,"offset");if(vvv){p->offset=mra_parse_uint(vvv);p->has_offset=1;} vvv=x_attr(pa,pna,"length");if(vvv){p->length=mra_parse_uint(vvv);p->has_length=1;} vvv=x_attr(pa,pna,"repeat");if(vvv){p->repeat=mra_parse_uint(vvv);} vvv=x_attr(pa,pna,"map");if(vvv){mra_strlcpy(p->map,vvv,sizeof(p->map));p->has_map=1;} } if(!psc){x_read_text(c,text,sizeof(text));mra_trim(text);if(text[0]){p->is_inline=1;p->data_len=mra_parse_hex_bytes(text,p->data,MRA_MAX_PART_DATA);} if(x_starts(c,"</")){char tn[32];c->p+=2;x_read_name(c,tn,sizeof(tn));while(c->p<c->end&&*c->p!='>')c->p++;if(c->p<c->end)c->p++;}} rom->part_count++; }
						else { pna=x_parse_attrs(c,pa,4,&psc); (void)pna; if(!psc) x_skip_to_close(c,tg); }
					}
				}
				il->part_count=rom->part_count-il->part_start;
				if (rom->seq_count < (int)(sizeof(rom->seq)/sizeof(rom->seq[0]))) { rom->seq[rom->seq_count].type='I'; rom->seq[rom->seq_count].idx=il_idx; rom->seq_count++; }
			}
		} else if (!mra_stricmp(tag,"patch")) {
			mra_patch_t *pt; char text[MRA_MAX_PATCH_DATA*2+16];
			if (rom->patch_count<MRA_MAX_PATCHES) { pt=&rom->patches[rom->patch_count++]; memset(pt,0,sizeof(*pt)); } else pt=NULL;
			na2=x_parse_attrs(c,a2,8,&sc2); {const char *vv=x_attr(a2,na2,"offset"); if(pt&&vv) pt->offset=mra_parse_uint(vv);} 
			if(!sc2){ x_read_text(c,text,sizeof(text)); if(pt) pt->data_len=mra_parse_hex_bytes(text,pt->data,MRA_MAX_PATCH_DATA); if(x_starts(c,"</")){char tn[32];c->p+=2;x_read_name(c,tn,sizeof(tn));while(c->p<c->end&&*c->p!='>')c->p++;if(c->p<c->end)c->p++;} }
		} else {
			na2=x_parse_attrs(c,a2,8,&sc2); (void)na2; if(!sc2) x_skip_to_close(c,tag);
		}
	}
	return 0;
}

static int parse_mra_doc(xmlc_t *c)
{
	while (c->p < c->end) {
		char tag[32]; xml_attr_t attrs[16]; int sc, na; char text[256];
		if (*c->p!='<') { c->p++; continue; }
		if (x_starts(c,"<!--")) { x_skip_comment(c); continue; }
		if (x_starts(c,"<?")) { while(c->p<c->end && !(c->p[0]=='?'&&c->p+1<c->end&&c->p[1]=='>')) c->p++; if(c->p<c->end) c->p+=2; continue; }
		if (x_starts(c,"</")) { c->p+=2; x_read_name(c,tag,sizeof(tag)); while(c->p<c->end&&*c->p!='>') c->p++; if(c->p<c->end) c->p++; continue; }
		c->p++; x_read_name(c,tag,sizeof(tag)); na=x_parse_attrs(c,attrs,16,&sc);

		if (!mra_stricmp(tag,"misterromdescription")) { if(sc) return 0; continue; }
		if (!mra_stricmp(tag,"name")) {
			if(!sc){ x_read_text(c,text,sizeof(text)); mra_trim(text); mra_strlcpy(mra.name,text,sizeof(mra.name)); if(x_starts(c,"</")){char tn[32];c->p+=2;x_read_name(c,tn,sizeof(tn));while(c->p<c->end&&*c->p!='>')c->p++;if(c->p<c->end)c->p++;} }
			continue;
		}
		if (!mra_stricmp(tag,"setname")) {
			if(!sc){ x_read_text(c,text,sizeof(text)); mra_trim(text); mra_strlcpy(mra.setname,text,sizeof(mra.setname)); if(x_starts(c,"</")){char tn[32];c->p+=2;x_read_name(c,tn,sizeof(tn));while(c->p<c->end&&*c->p!='>')c->p++;if(c->p<c->end)c->p++;} }
			continue;
		}
		if (!mra_stricmp(tag,"rbf")) {
			if(!sc){ x_read_text(c,text,sizeof(text)); mra_trim(text); mra_strlcpy(mra.rbf,text,sizeof(mra.rbf)); if(x_starts(c,"</")){char tn[32];c->p+=2;x_read_name(c,tn,sizeof(tn));while(c->p<c->end&&*c->p!='>')c->p++;if(c->p<c->end)c->p++;} }
			continue;
		}
		if (!mra_stricmp(tag,"buttons")) {
			const char *v=x_attr(attrs,na,"names"); if(v) mra_strlcpy(mra.buttons,v,sizeof(mra.buttons));
			if(!sc) x_skip_to_close(c,"buttons");
			continue;
		}
		if (!mra_stricmp(tag,"switches")) {
			const char *v=x_attr(attrs,na,"default");
			if(v) {
				/* store as conf_default-like? MRA switches default is comma/hex string; keep raw in conf for now not directly used.
				 * Also parse as hex bytes into uint64 little-endian if possible */
				char tmp[64]; int bi=0; const char *p=v; uint64_t def=0;
				mra_strlcpy(tmp,v,sizeof(tmp));
				/* parse comma-separated hex bytes */
				while(*p && bi<8){ while(*p==' '||*p==',')p++; if(!*p)break; {
					char hb[3]={0,0,0}; int n=0; while(*p && *p!=',' && n<2){ hb[n++]=*p++; } hb[n]=0; if(n) { def |= ((uint64_t)strtoul(hb,NULL,16) & 0xff) << (8*bi); bi++; }
				}}
				mra.conf_default = def;
			}
			/* We could convert <dip> to ARC CONF string, but minimal first pass: ignore dips for now except default */
			if(!sc) x_skip_to_close(c,"switches");
			continue;
		}
		if (!mra_stricmp(tag,"rom")) { parse_rom(c,attrs,na,sc); continue; }
		if (!mra_stricmp(tag,"nvram")) {
			const char *v;
			v=x_attr(attrs,na,"index"); if(v) mra.nvram_index=atoi(v); else mra.nvram_index=0;
			v=x_attr(attrs,na,"size"); if(v) mra.nvram_size=(int)mra_parse_uint(v);
			mra.has_nvram=1;
			if(!sc) x_skip_to_close(c,"nvram");
			continue;
		}
		/* unknown tag: skip */
		if(!sc) x_skip_to_close(c,tag);
	}
	return 0;
}

/* ---- Public getters ---- */
char *mra_get_rbfname(void) { return mra.rbf; }
char *mra_get_name(void) { return mra.name[0] ? mra.name : mra.setname; }
char *mra_get_setname(void) { return mra.setname; }
char *mra_get_buttons(void) { return mra.buttons; }
uint64_t mra_get_default(void) { return mra.conf_default; }
char *mra_get_conf(void) { return mra.conf; }
int mra_get_rom_index(void) { return 0; }
int mra_has_nvram(void) { return mra.has_nvram; }
int mra_get_nvram_index(void) { return mra.nvram_index; }
int mra_get_nvram_size(void) { return mra.nvram_size; }
int mra_is_loaded(void) { return mra_loaded; }

int mra_open(const char *fname)
{
	FIL f;
	UINT br;
	static char buf[8192];
	xmlc_t c;

	mra_reset();
	if (f_open(&f, fname, FA_READ) != FR_OK) {
		iprintf("MRA: cannot open %s\n", fname);
		return -1;
	}
	br = 0;
	f_read(&f, buf, sizeof(buf)-1, &br);
	f_close(&f);
	buf[br] = 0;
	iprintf("MRA: read %d bytes from %s\n", (int)br, fname);

	c.p = buf; c.end = buf + br;
	parse_mra_doc(&c);
	iprintf("MRA: name=%s rbf=%s set=%s roms=%d\n", mra.name, mra.rbf, mra.setname, mra.rom_count);
	mra_loaded = 1;
	return 0;
}

/* ---- ROM building / sending ---- */
static int mra_file_exists(const char *path)
{
	FILINFO fno;
	return f_stat(path, &fno) == FR_OK;
}

static int mra_find_zip(const char *zipname, char *outpath, int outsz)
{
	static const char *dirs[] = { "/games/mame/", "/games/hbmame/", "/_Arcade/mame/", "/_Arcade/", "/mame/", "/" , 0 };
	int i;
	if (!zipname || !*zipname) return 0;
	for (i=0; dirs[i]; i++) {
		strncpy(outpath, dirs[i], outsz-1); outpath[outsz-1]=0;
		strncat(outpath, zipname, outsz-strlen(outpath)-1);
		if (mra_file_exists(outpath)) return 1;
	}
	return 0;
}

/* streaming write context for data_io */
typedef struct {
	int started;
	char index;
	uint32_t sent;
} mra_send_ctx_t;

static int mra_dataio_write(const uint8_t *buf, uint32_t len, void *ctx)
{
	mra_send_ctx_t *s = (mra_send_ctx_t*)ctx;
	uint32_t i;
	if (!s->started) {
		EnableFpga();
		SPI(DIO_FILE_TX_DAT);
		s->started = 1;
	}
	/* SPI send bytes */
	for (i=0; i<len; i++) SPI(buf[i]);
	s->sent += len;
	/* keep SPI enabled for stream; caller will DisableFpga on boundaries if needed? 
	 * For large streams we keep it enabled - same as data_io_file_tx_send does. */
	return 0;
}

static void mra_tx_begin(char index, uint32_t size, const char *ext)
{
	char e[3] = {' ',' ',' '};
	if (ext) { if(ext[0]) e[0]=toupper(ext[0]); if(ext[1]) e[1]=toupper(ext[1]); if(ext[2]) e[2]=toupper(ext[2]); }
	data_io_set_index(index);
	EnableFpga();
	SPI(DIO_FILE_INFO);
	spi_n(0, 8);
	spi8(e[0]); spi8(e[1]); spi8(e[2]);
	spi8(0); /* attr */
	spi8(0); spi16(0); spi16(0); spi16(0); spi16(0); spi16(0); spi16(0); spi16(0);
	spi32le(size);
	DisableFpga();
	data_io_file_tx_start();
}

static void mra_tx_end(void)
{
	data_io_file_tx_done();
}

/* Send raw buffer as data_io stream chunk (assumes tx started) */
static void mra_spi_send_buf(const uint8_t *buf, uint32_t len)
{
	uint32_t i;
	EnableFpga();
	SPI(DIO_FILE_TX_DAT);
	for (i = 0; i < len; i++) SPI(buf[i]);
	DisableFpga();
}

static void mra_spi_fill(uint8_t val, uint32_t len)
{
	uint8_t buf[512];
	memset(buf, val, sizeof(buf));
	while (len > 0) {
		uint32_t chunk = len > sizeof(buf) ? sizeof(buf) : len;
		/* reuse buf only if val==0 or already set; memset done */
		if (val != 0) memset(buf, val, chunk);
		mra_spi_send_buf(buf, chunk);
		len -= chunk;
	}
}

/* Context for extracting zip entry into a FIL */
typedef struct { FIL *f; uint32_t written; } zip_to_file_ctx_t;
static int zip_write_to_file(const uint8_t *buf, uint32_t len, void *ctx)
{
	zip_to_file_ctx_t *z = (zip_to_file_ctx_t*)ctx;
	UINT bw = 0;
	if (f_write(z->f, buf, len, &bw) != FR_OK) return -1;
	z->written += bw;
	return (bw == len) ? 0 : -1;
}

/* Extract a named file from zip into open FIL (append). */
static int mra_extract_zip_to_fil(const char *zippath, const char *name, FIL *out, uint32_t *written)
{
	FIL zf;
	int rc;
	zip_to_file_ctx_t ctx;
	if (f_open(&zf, zippath, FA_READ) != FR_OK) return -1;
	g_zip_fil = &zf;
	g_zip_write_cb = zip_write_to_file;
	g_zip_write_ctx = &ctx;
	g_zip_write_err = 0;
	ctx.f = out; ctx.written = 0;
	rc = ZIP_Extract(name);
	f_close(&zf);
	g_zip_fil = NULL;
	g_zip_write_cb = NULL;
	g_zip_write_ctx = NULL;
	if (written) *written = ctx.written;
	if (rc != 0 || g_zip_write_err) return -1;
	return 0;
}

static int mra_extract_zip_to_fil_crc(const char *zippath, uint32_t crc, FIL *out, uint32_t *written)
{
	FIL zf;
	int rc;
	zip_to_file_ctx_t ctx;
	if (f_open(&zf, zippath, FA_READ) != FR_OK) return -1;
	g_zip_fil = &zf;
	g_zip_write_cb = zip_write_to_file;
	g_zip_write_ctx = &ctx;
	g_zip_write_err = 0;
	ctx.f = out; ctx.written = 0;
	rc = ZIP_ExtractEx(NULL, crc, 1);
	f_close(&zf);
	g_zip_fil = NULL;
	g_zip_write_cb = NULL;
	g_zip_write_ctx = NULL;
	if (written) *written = ctx.written;
	if (rc != 0 || g_zip_write_err) return -1;
	return 0;
}

/* Copy a file range to output FIL */
static int mra_copy_file_to_fil(const char *path, uint32_t offset, uint32_t length, int has_length, FIL *out)
{
	FIL in;
	UINT br, bw;
	static uint8_t buf[512];
	uint32_t remaining;
	if (f_open(&in, path, FA_READ) != FR_OK) return -1;
	if (offset) f_lseek(&in, offset);
	remaining = has_length ? length : (uint32_t)(f_size(&in) - offset);
	while (remaining > 0) {
		uint32_t chunk = remaining > sizeof(buf) ? sizeof(buf) : remaining;
		if (f_read(&in, buf, chunk, &br) != FR_OK || br == 0) { f_close(&in); return -1; }
		if (f_write(out, buf, br, &bw) != FR_OK || bw != br) { f_close(&in); return -1; }
		remaining -= br;
		if (br < chunk) break;
	}
	f_close(&in);
	return 0;
}

/* ---- build ROM to temp file ---- */
static int mra_append_inline_part(FIL *out, mra_part_t *p)
{
	uint32_t rep = p->repeat ? p->repeat : 1;
	uint32_t r, i;
	if (p->data_len <= 0) {
		/* repeat 00 bytes if repeat given but no data */
		uint8_t z = 0;
		for (r = 0; r < rep; r++) {
			UINT bw;
			if (f_write(out, &z, 1, &bw) != FR_OK) return -1;
		}
		return 0;
	}
	for (r = 0; r < rep; r++) {
		for (i = 0; i < (uint32_t)p->data_len; i++) {
			UINT bw;
			if (f_write(out, &p->data[i], 1, &bw) != FR_OK) return -1;
		}
	}
	return 0;
}

static int mra_find_part_file(mra_rom_t *rom, mra_part_t *p, char *zippath, int zipsz, char *fname, int fnamesz)
{
	char zipname[64];
	mra_strlcpy(zipname, p->zip[0] ? p->zip : rom->zip, sizeof(zipname));
	mra_strlcpy(fname, p->name, fnamesz);
	if (!zipname[0]) {
		/* no zip: try file directly in common dirs */
		static const char *dirs[] = { "/games/mame/", "/_Arcade/mame/", "/_Arcade/", "/", 0 };
		int i;
		for (i=0; dirs[i]; i++) {
			strncpy(zippath, dirs[i], zipsz-1); zippath[zipsz-1]=0;
			strncat(zippath, fname, zipsz-strlen(zippath)-1);
			if (mra_file_exists(zippath)) { fname[0]=0; return 1; /* direct file */ }
		}
		return 0;
	}
	if (!mra_find_zip(zipname, zippath, zipsz)) return 0;
	return 2; /* zip found */
}

static int mra_append_file_part(FIL *out, mra_rom_t *rom, mra_part_t *p)
{
	char zippath[128];
	char fname[64];
	int src = mra_find_part_file(rom, p, zippath, sizeof(zippath), fname, sizeof(fname));
	if (!src) { iprintf("MRA: part not found: %s\n", p->name); return -1; }
	if (src == 1) {
		/* direct file */
		return mra_copy_file_to_fil(zippath, p->has_offset ? p->offset : 0, p->length, p->has_length, out);
	}
	/* zip: extract to temp then copy, or stream-extract */
	{
		FIL tmp;
		uint32_t written = 0;
		if (f_open(&tmp, "/MRA_TMP.BIN", FA_CREATE_ALWAYS|FA_WRITE|FA_READ) != FR_OK) return -1;
		if (mra_extract_zip_to_fil(zippath, fname, &tmp, &written) != 0) {
			int ok2 = 0;
			if (p->has_crc) {
				f_close(&tmp);
				if (f_open(&tmp, "/MRA_TMP.BIN", FA_CREATE_ALWAYS|FA_WRITE|FA_READ) == FR_OK) {
					ok2 = (mra_extract_zip_to_fil_crc(zippath, p->crc, &tmp, &written) == 0);
				}
			}
			if (!ok2) { f_close(&tmp); iprintf("MRA: extract fail %s in %s\n", fname, zippath); return -1; }
		}
		/* copy from tmp to out with offset/length */
		f_lseek(&tmp, p->has_offset ? p->offset : 0);
		{
			uint32_t remaining = p->has_length ? p->length : (written - (p->has_offset ? p->offset : 0));
			static uint8_t buf[512];
			while (remaining > 0) {
				uint32_t chunk = remaining > sizeof(buf) ? sizeof(buf) : remaining;
				UINT br, bw;
				if (f_read(&tmp, buf, chunk, &br) != FR_OK || br==0) break;
				if (f_write(out, buf, br, &bw) != FR_OK) { f_close(&tmp); return -1; }
				remaining -= br;
			}
		}
		f_close(&tmp);
	}
	return 0;
}

/* Read whole file into memory? No, too big. Interleave: read chunks from each source. */
static int mra_append_interleave(FIL *out, mra_rom_t *rom, mra_interleave_t *il)
{
	int i, n = il->part_count;
	FIL tmps[MRA_MAX_INTERLEAVE];
	uint32_t sizes[MRA_MAX_INTERLEAVE];
	uint8_t maps[MRA_MAX_INTERLEAVE];
	int ok = 0;
	if (n <= 0) return 0;
	if (n > MRA_MAX_INTERLEAVE) n = MRA_MAX_INTERLEAVE;
	for (i=0;i<n;i++){ memset(&tmps[i],0,sizeof(tmps[i])); sizes[i]=0; maps[i]=0x01; }

	/* extract each part to its own temp file */
	for (i=0; i<n; i++) {
		mra_part_t *p = &rom->parts[il->part_start + i];
		char tname[16];
		uint32_t written = 0;
		siprintf(tname, "/MRA_I%d.BIN", i);
		if (f_open(&tmps[i], tname, FA_CREATE_ALWAYS|FA_WRITE|FA_READ) != FR_OK) goto done;
		/* write part content to temp */
		if (p->is_inline) {
			if (mra_append_inline_part(&tmps[i], p) != 0) goto done;
		} else if (p->name[0]) {
			char zippath[128], fname[64];
			int src = mra_find_part_file(rom, p, zippath, sizeof(zippath), fname, sizeof(fname));
			if (!src) { iprintf("MRA: interleave part missing %s\n", p->name); goto done; }
			if (src == 1) {
				if (mra_copy_file_to_fil(zippath, p->has_offset?p->offset:0, p->length, p->has_length, &tmps[i])!=0) goto done;
			} else {
				if (mra_extract_zip_to_fil(zippath, fname, &tmps[i], &written) != 0) {
					if (p->has_crc) {
						/* retry by CRC when name doesn't match (e.g. eeprom name differs) */
						f_lseek(&tmps[i], 0);
						if (mra_extract_zip_to_fil_crc(zippath, p->crc, &tmps[i], &written) != 0) goto done;
					} else {
						goto done;
					}
				}
				(void)written;
			}
		} else {
			/* unnamed inline/repeat */
			if (mra_append_inline_part(&tmps[i], p) != 0) goto done;
		}
		sizes[i] = (uint32_t)f_size(&tmps[i]);
		/* map: bitmask string like "01" "10" "12" (hex nibbles) */
		if (p->has_map && p->map[0]) {
			/* parse as hex value; MiSTer uses bitmask per output byte lane */
			maps[i] = (uint8_t)strtoul(p->map, NULL, 16);
		} else {
			maps[i] = (uint8_t)(1u << i); /* fallback */
		}
		f_lseek(&tmps[i], 0);
	}

	/* Interleave: output_width in bits. map is a string of digits per output byte lane.
	 * Digit '0' = not provided by this part, '1'..'9' = source byte index (1-based) in group.
	 * Common: output=16 map="12" identity, map="21" byteswap. output=32 map="0001" takes 4th byte. */
	{
		int group = il->output_width / 8;
		uint32_t groups;
		uint32_t g;
		if (group < 1) group = 1;
		if (group > 8) group = 8;
		/* determine group count from max source size; each source provides bytes mapped to it */
		groups = 0;
		for (i=0; i<n; i++) {
			mra_part_t *p = &rom->parts[il->part_start + i];
			int lanes_for_part = 0;
			if (p->has_map && p->map[0]) {
				int k; for (k=0; k<(int)strlen(p->map) && k<group; k++) if (p->map[k]!='0') lanes_for_part++;
			} else {
				lanes_for_part = group;
			}
			if (lanes_for_part > 0) {
				uint32_t pg = (sizes[i] + lanes_for_part - 1) / lanes_for_part;
				if (pg > groups) groups = pg;
			}
		}
		for (g = 0; g < groups; g++) {
			int lane;
			for (lane = 0; lane < group; lane++) {
				uint8_t b = 0;
				int found = 0;
				for (i=0; i<n; i++) {
					mra_part_t *p = &rom->parts[il->part_start + i];
					const char *map = p->has_map ? p->map : NULL;
					int src_lane = -1;
					if (map && map[0]) {
						int mlen = (int)strlen(map);
						if (lane < mlen && map[lane] != '0') {
							int v = map[lane] - '1'; /* 0-based */
							src_lane = (group - 1) - v; /* MiSTer map: "12" on 16-bit swaps bytes */
							if (src_lane < 0) src_lane = 0;
						}
					} else if (n == 1) {
						src_lane = lane;
					}
					if (src_lane >= 0) {
						/* compute sequential index within this part: count how many lanes this part fills per group */
						int lanes_per_group = 0;
						int lane_ord = 0;
						int k, mlen2 = map ? (int)strlen(map) : group;
						if (map && map[0]) {
							for (k=0; k<mlen2 && k<group; k++) { if (map[k]!='0') { if (k==lane) lane_ord = lanes_per_group; lanes_per_group++; } }
						} else { lanes_per_group = group; lane_ord = lane; }
						{
							uint32_t srcpos;
							if (lanes_per_group == group)
								srcpos = g * (uint32_t)group + (uint32_t)src_lane; /* full-width: map is permutation */
							else
								srcpos = g * (uint32_t)lanes_per_group + (uint32_t)lane_ord; /* split: sequential within part */
							UINT br = 0;
							if (srcpos < sizes[i]) { f_lseek(&tmps[i], srcpos); f_read(&tmps[i], &b, 1, &br); if(!br) b=0; }
						}
						found = 1;
						break;
					}
				}
				if (!found) b = 0;
				{ UINT bw; f_write(out, &b, 1, &bw); }
			}
		}
	}
	ok = 1;
done:
	for (i=0;i<n;i++) if (tmps[i].obj.fs) f_close(&tmps[i]);
	return ok ? 0 : -1;
}

static int mra_build_rom(mra_rom_t *rom, const char *outpath)
{
	FIL out;
	int i;
	if (f_open(&out, outpath, FA_CREATE_ALWAYS|FA_WRITE|FA_READ) != FR_OK) {
		iprintf("MRA: cannot create %s\n", outpath);
		return -1;
	}

	if (rom->seq_count > 0) {
		for (i = 0; i < rom->seq_count; i++) {
			if (rom->seq[i].type == 'P') {
				mra_part_t *p = &rom->parts[rom->seq[i].idx];
				if (p->interleave_idx >= 0) continue;
				if (p->is_inline || !p->name[0]) {
					if (mra_append_inline_part(&out, p) != 0) { f_close(&out); return -1; }
				} else {
					if (mra_append_file_part(&out, rom, p) != 0) { f_close(&out); return -1; }
				}
			} else if (rom->seq[i].type == 'I') {
				if (mra_append_interleave(&out, rom, &rom->interleaves[rom->seq[i].idx]) != 0) { f_close(&out); return -1; }
			}
		}
	} else {
		for (i = 0; i < rom->part_count; i++) {
			mra_part_t *p = &rom->parts[i];
			if (p->interleave_idx >= 0) continue;
			if (p->is_inline || !p->name[0]) {
				if (mra_append_inline_part(&out, p) != 0) { f_close(&out); return -1; }
			} else {
				if (mra_append_file_part(&out, rom, p) != 0) { f_close(&out); return -1; }
			}
		}
		for (i = 0; i < rom->interleave_count; i++) {
			if (mra_append_interleave(&out, rom, &rom->interleaves[i]) != 0) { f_close(&out); return -1; }
		}
	}

	for (i = 0; i < rom->patch_count; i++) {
		mra_patch_t *pt = &rom->patches[i];
		UINT bw;
		f_lseek(&out, pt->offset);
		if (f_write(&out, pt->data, pt->data_len, &bw) != FR_OK) { f_close(&out); return -1; }
	}

	f_close(&out);
	iprintf("MRA: built ROM %s\n", outpath);
	return 0;
}

static int mra_send_rom_file(const char *path, char index)
{
	FIL f;
	if (f_open(&f, path, FA_READ) != FR_OK) {
		iprintf("MRA: cannot open ROM %s\n", path);
		return -1;
	}
	iprintf("MRA: sending ROM index %d size %llu\n", index, (unsigned long long)f_size(&f));
	data_io_file_tx(&f, index, "ROM");
	f_close(&f);
	return 0;
}

int mra_send_roms(void)
{
	int i;
	int sent = 0;
	if (!mra.rom_count) {
		iprintf("MRA: no ROMs to send\n");
		return 0;
	}

	/* Send ROM index 0 and others */
	for (i = 0; i < mra.rom_count; i++) {
		mra_rom_t *rom = &mra.roms[i];
		char outname[32];
		if (!rom->present) continue;
		siprintf(outname, "/MRA_ROM%d.BIN", rom->index);
		if (mra_build_rom(rom, outname) != 0) {
			iprintf("MRA: failed to build rom index %d\n", rom->index);
			continue;
		}
		if (mra_send_rom_file(outname, (char)rom->index) != 0) {
			iprintf("MRA: failed to send rom index %d\n", rom->index);
			continue;
		}
		sent++;
	}

	iprintf("MRA: sent %d rom(s)\n", sent);
	return sent ? 0 : -1;
}
