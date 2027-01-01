/* Client-family compatibility classification, not authentication or a
 * persistent device identifier. No allocation, globals, probes or IO.
 * The serialized connection owner owns the value state. */
#ifndef TELNETTY_FINGERPRINT_H
#define TELNETTY_FINGERPRINT_H
#include "telnetty_terminal.h"
#ifdef __cplusplus
extern "C" {
#endif

#define TELNETTY_FINGERPRINT_MAX_NAME 128u
#define TELNETTY_FINGERPRINT_MAX_HELLO 1024u
typedef enum {
    TELNETTY_CLIENT_UNKNOWN = 0, TELNETTY_CLIENT_MUDLET,
    TELNETTY_CLIENT_MUSHCLIENT, TELNETTY_CLIENT_TINTIN,
    TELNETTY_CLIENT_BEIPMU, TELNETTY_CLIENT_PUTTY,
    TELNETTY_CLIENT_TINYFUGUE, TELNETTY_CLIENT_OTHER,
    TELNETTY_CLIENT_TELNETTY, TELNETTY_CLIENT_ESCAPADE
} telnetty_client_type_t;
typedef enum {
    TELNETTY_FINGERPRINT_UNKNOWN = 0,
    TELNETTY_FINGERPRINT_SELF_REPORTED,
    TELNETTY_FINGERPRINT_CORROBORATED,
    TELNETTY_FINGERPRINT_CONFLICTING
} telnetty_fingerprint_confidence_t;
enum {
    TELNETTY_FINGERPRINT_TTYPE = 1u,
    TELNETTY_FINGERPRINT_GMCP = 2u
};
typedef struct {
    telnetty_client_type_t type;
    telnetty_fingerprint_confidence_t confidence;
    unsigned evidence;
    char name[TELNETTY_FINGERPRINT_MAX_NAME];
    char version[TELNETTY_FINGERPRINT_MAX_NAME];
} telnetty_client_fingerprint_t;
/* Optional trusted local aliases. NUL-terminated printable ASCII strings,
 * nonempty <=127 bytes; type must be a concrete family. Custom entries
 * take precedence; keep table and strings immutable through state lifetime. */
typedef struct {
    const char* alias;
    telnetty_client_type_t type;
    const char* canonical;
} telnetty_fingerprint_alias_t;
typedef struct {
    const telnetty_fingerprint_alias_t* aliases;
    size_t alias_count;
    char ttype[TELNETTY_FINGERPRINT_MAX_NAME];
    char gmcp_name[TELNETTY_FINGERPRINT_MAX_NAME];
    char gmcp_version[TELNETTY_FINGERPRINT_MAX_NAME];
    telnetty_client_fingerprint_t current;
    uint64_t generation;
} telnetty_fingerprint_state_t;

static inline unsigned char telnetty__fp_lower(unsigned char c) {
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a'-'A')) : c;
}
static inline bool telnetty__fp_equal(const char* a,const char* b,size_t n) {
    for (size_t i=0;i<n;++i)
        if (telnetty__fp_lower((unsigned char)a[i]) != telnetty__fp_lower((unsigned char)b[i])) return false;
    return true;
}
static inline bool telnetty__fp_name(const char* p,size_t n) {
    if ((!p && n) || n >= TELNETTY_FINGERPRINT_MAX_NAME) return false;
    for (size_t i=0;i<n;++i)
        if ((unsigned char)p[i] < 32u || (unsigned char)p[i] > 126u) return false;
    return true;
}
static inline bool telnetty__fp_digit(char c) { return c >= '0' && c <= '9'; }
static inline void telnetty__fp_copy(char* dst,const char* src,size_t n) {
    if (n) memcpy(dst,src,n);
    dst[n]='\0';
}
/* Init/reset state. All inputs nonaliasing; state is exclusive to owner.
 * NULL table with zero count selects built-ins. 0 success, -1 invalid
 * (unchanged). No alignment beyond natural C struct alignment. */
static inline int telnetty_fingerprint_init(telnetty_fingerprint_state_t* s,
    const telnetty_fingerprint_alias_t* aliases,size_t count) {
    if (!s || (!aliases && count)) return -1;
    for (size_t i=0;i<count;++i) {
        const telnetty_fingerprint_alias_t* a=&aliases[i];
        if (!a->alias || !a->canonical || !*a->alias || !*a->canonical ||
            a->type<=TELNETTY_CLIENT_UNKNOWN || a->type==TELNETTY_CLIENT_OTHER ||
            !telnetty__fp_name(a->alias,strlen(a->alias)) ||
            !telnetty__fp_name(a->canonical,strlen(a->canonical))) return -1;
    }
    memset(s,0,sizeof(*s));
    s->aliases=aliases; s->alias_count=count;
    return 0;
}
static inline const telnetty_fingerprint_alias_t* telnetty__fp_match_table(
    const telnetty_fingerprint_alias_t* table,size_t count,const char* name,
    bool ttype,const char** version) {
    size_t n=strlen(name), bestlen=0;
    const telnetty_fingerprint_alias_t* best=NULL;
    for (size_t i=0;i<count;++i) {
        size_t k=strlen(table[i].alias);
        if (k>n || k<=bestlen || !telnetty__fp_equal(name,table[i].alias,k)) continue;
        const char* v=name+k;
        if (*v) {
            if (!ttype || *v!=' ') continue;
            while (*v==' ') ++v;
            if (!telnetty__fp_digit(*v) && !((*v=='v'||*v=='V') && telnetty__fp_digit(v[1]))) continue;
        }
        best=&table[i]; bestlen=k; *version=v;
    }
    return best;
}
static inline const telnetty_fingerprint_alias_t* telnetty__fp_match(
    const telnetty_fingerprint_state_t* s,const char* name,bool ttype,const char** version) {
    /* Seed names from Damus' unfinished module, plus our own client.
     * No version/capability claims from these names. */
    static const telnetty_fingerprint_alias_t known[]={
        {"Mudlet",TELNETTY_CLIENT_MUDLET,"Mudlet"},
        {"MUSHclient",TELNETTY_CLIENT_MUSHCLIENT,"MUSHclient"},
        {"TinTin",TELNETTY_CLIENT_TINTIN,"TinTin++"},
        {"TinTin++",TELNETTY_CLIENT_TINTIN,"TinTin++"},
        {"BeipMU",TELNETTY_CLIENT_BEIPMU,"BeipMU"},
        {"Beip",TELNETTY_CLIENT_BEIPMU,"BeipMU"},
        {"PuTTY",TELNETTY_CLIENT_PUTTY,"PuTTY"},
        {"TinyFugue",TELNETTY_CLIENT_TINYFUGUE,"TinyFugue"},
        {"Telnetty",TELNETTY_CLIENT_TELNETTY,"Telnetty"},
        {"ESCapade",TELNETTY_CLIENT_ESCAPADE,"ESCapade"}
    };
    *version="";
    const telnetty_fingerprint_alias_t* a=telnetty__fp_match_table(
        s->aliases,s->alias_count,name,ttype,version);
    return a?a:telnetty__fp_match_table(known,sizeof(known)/sizeof(known[0]),name,ttype,version);
}
static inline void telnetty__fp_recompute(telnetty_fingerprint_state_t* s) {
    telnetty_client_fingerprint_t next;
    memset(&next,0,sizeof(next));
    const char *tv,*unused;
    const telnetty_fingerprint_alias_t* t=telnetty__fp_match(s,s->ttype,true,&tv);
    const telnetty_fingerprint_alias_t* g=telnetty__fp_match(s,s->gmcp_name,false,&unused);
    bool hello=s->gmcp_name[0]!='\0';
    if (t) next.evidence|=TELNETTY_FINGERPRINT_TTYPE;
    if (hello) next.evidence|=TELNETTY_FINGERPRINT_GMCP;
    if (t && hello && (!g || t->type!=g->type ||
        (*tv && s->gmcp_version[0] && strcmp(tv,s->gmcp_version)))) {
        next.confidence=TELNETTY_FINGERPRINT_CONFLICTING;
    } else if (t || hello) {
        const telnetty_fingerprint_alias_t* a=g?g:t;
        next.type=a?a->type:TELNETTY_CLIENT_OTHER;
        next.confidence=t&&g?TELNETTY_FINGERPRINT_CORROBORATED:TELNETTY_FINGERPRINT_SELF_REPORTED;
        const char* name=a?a->canonical:s->gmcp_name;
        const char* version=hello&&s->gmcp_version[0]?s->gmcp_version:tv;
        telnetty__fp_copy(next.name,name,strlen(name));
        telnetty__fp_copy(next.version,version,strlen(version));
    }
    if (s->current.type!=next.type || s->current.confidence!=next.confidence ||
        s->current.evidence!=next.evidence || strcmp(s->current.name,next.name) ||
        strcmp(s->current.version,next.version)) {
        s->current=next; ++s->generation;
    }
}
/* Observe a validated MTTS first response or a legacy TTYPE identity.
 * Borrow bytes for call only, no overlap with state; empty clears claim.
 * Strict printable ASCII, no truncation; invalid returns -1 unchanged.
 * 0 unchanged classification, 1 changed (generation increments). */
static inline int telnetty_fingerprint_observe_ttype(telnetty_fingerprint_state_t* s,
    const char* name,size_t n) {
    if (!s || !telnetty__fp_name(name,n)) return -1;
    uint64_t before=s->generation;
    telnetty__fp_copy(s->ttype,name,n); telnetty__fp_recompute(s);
    return s->generation!=before;
}
/* Observe structurally decoded Core.Hello client/version strings. No
 * allocation; borrowed nonaliasing spans, empty name+version clears.
 * Invalid (-1) preserves previous evidence; 0 unchanged, 1 changed. */
static inline int telnetty_fingerprint_observe_hello(telnetty_fingerprint_state_t* s,
    const char* name,size_t n,const char* version,size_t v) {
    if (!s || (!n && v) || !telnetty__fp_name(name,n) || !telnetty__fp_name(version,v)) return -1;
    uint64_t before=s->generation;
    telnetty__fp_copy(s->gmcp_name,name,n); telnetty__fp_copy(s->gmcp_version,version,v);
    telnetty__fp_recompute(s); return s->generation!=before;
}
/* Small bounded Core.Hello decoder, not a general JSON API. Accept
 * printable ASCII identity strings (including ASCII Unicode escapes),
 * ignore other JSON values, cap nesting and total bytes. Decoded identity
 * strings must fit, no silent truncation. Non-ASCII raw JSON is rejected
 * conservatively; applications with full Unicode JSON can pass decoded
 * ASCII identities to observe_hello instead. */
typedef struct { const uint8_t* p; const uint8_t* end; } telnetty__fp_json_t;
static inline void telnetty__fp_ws(telnetty__fp_json_t* j) {
    while (j->p!=j->end && (*j->p==' '||*j->p=='\t'||*j->p=='\r'||*j->p=='\n')) ++j->p;
}
static inline bool telnetty__fp_take(telnetty__fp_json_t* j,uint8_t c) {
    telnetty__fp_ws(j);
    if (j->p==j->end || *j->p!=c) return false;
    ++j->p; return true;
}
static inline bool telnetty__fp_hex4(telnetty__fp_json_t* j,unsigned* out) {
    unsigned x=0;
    for (unsigned i=0;i<4;++i) {
        if (j->p==j->end) return false;
        unsigned char c=telnetty__fp_lower(*j->p++);
        if (c>='0'&&c<='9') x=x*16u+(unsigned)(c-'0');
        else if (c>='a'&&c<='f') x=x*16u+(unsigned)(c-'a'+10);
        else return false;
    }
    *out=x; return true;
}
/* If out is NULL validate/skip. Otherwise set valid=false for unsupported
 * decoded characters/length while still consuming the complete string. */
static inline bool telnetty__fp_string(telnetty__fp_json_t* j,char* out,bool* valid) {
    if (!telnetty__fp_take(j,'"')) return false;
    size_t n=0; bool fit=true;
    while (j->p!=j->end) {
        unsigned c=*j->p++;
        if (c=='"') {
            if (out) { out[n]='\0'; *valid=fit; }
            return true;
        }
        if (c<32u || c>126u) return false;
        if (c=='\\') {
            if (j->p==j->end) return false;
            c=*j->p++;
            if (c=='u') {
                if (!telnetty__fp_hex4(j,&c)) return false;
                if (c>=0xd800u && c<=0xdbffu) {
                    if ((size_t)(j->end-j->p)<2u || j->p[0]!='\\' || j->p[1]!='u') return false;
                    j->p+=2; unsigned low;
                    if (!telnetty__fp_hex4(j,&low)||low<0xdc00u||low>0xdfffu) return false;
                } else if (c>=0xdc00u&&c<=0xdfffu) return false;
            } else if (c=='"' || c=='\\' || c=='/') { /* literal */ }
            else if (c=='b'||c=='f'||c=='n'||c=='r'||c=='t') c=0;
            else return false;
        }
        if (out) {
            if (c<32u || c>126u || n>=TELNETTY_FINGERPRINT_MAX_NAME-1u) fit=false;
            else out[n++]=(char)c;
        }
    }
    return false;
}
static inline bool telnetty__fp_literal(telnetty__fp_json_t* j,const char* word) {
    size_t n=strlen(word);
    if ((size_t)(j->end-j->p)<n || memcmp(j->p,word,n)) return false;
    j->p+=n; return true;
}
static inline bool telnetty__fp_jdigit(telnetty__fp_json_t* j) {
    return j->p!=j->end&&*j->p>='0'&&*j->p<='9';
}
static inline bool telnetty__fp_number(telnetty__fp_json_t* j) {
    if (j->p!=j->end && *j->p=='-') ++j->p;
    if (!telnetty__fp_jdigit(j)) return false;
    if (*j->p++!='0') while(telnetty__fp_jdigit(j)) ++j->p;
    if (j->p!=j->end&&*j->p=='.') {
        ++j->p; if(!telnetty__fp_jdigit(j)) return false;
        while(telnetty__fp_jdigit(j)) ++j->p;
    }
    if (j->p!=j->end&&(*j->p=='e'||*j->p=='E')) {
        ++j->p;
        if(j->p!=j->end&&(*j->p=='+'||*j->p=='-')) ++j->p;
        if(!telnetty__fp_jdigit(j)) return false;
        while(telnetty__fp_jdigit(j)) ++j->p;
    }
    return true;
}
static inline bool telnetty__fp_value(telnetty__fp_json_t* j,unsigned depth) {
    telnetty__fp_ws(j);
    if (j->p==j->end||depth>8u) return false;
    unsigned char c=*j->p;
    if(c=='"') return telnetty__fp_string(j,NULL,NULL);
    if(c=='{'||c=='[') {
        ++j->p;
        uint8_t close=c=='{'?'}':']';
        if(telnetty__fp_take(j,close)) return true;
        do {
            if(c=='{'&&(!telnetty__fp_string(j,NULL,NULL)||!telnetty__fp_take(j,':'))) return false;
            if(!telnetty__fp_value(j,depth+1u)) return false;
            if(telnetty__fp_take(j,close)) return true;
        } while(telnetty__fp_take(j,','));
        return false;
    }
    if(c=='t') return telnetty__fp_literal(j,"true");
    if(c=='f') return telnetty__fp_literal(j,"false");
    if(c=='n') return telnetty__fp_literal(j,"null");
    return telnetty__fp_number(j);
}
/* Observe a whole GMCP SB payload, after negotiation, with exact byte
 * length (not a C string). Non-Core.Hello returns 0. Recognize the exact
 * package and client/version keys case-insensitively; duplicate keys
 * rejected. Missing version allowed, missing/empty client rejected.
 * No allocations; malformed/unsupported hello returns -1 unchanged.
 * 0 unchanged classification, 1 changed. Caller owns serialization. */
static inline int telnetty_fingerprint_observe_gmcp(telnetty_fingerprint_state_t* s,
    const uint8_t* data,size_t n) {
    static const char package[]="Core.Hello";
    if (!s || (!data && n)) return -1;
    size_t k=sizeof(package)-1u;
    if (n<k || !telnetty__fp_equal((const char*)data,package,k)) return 0;
    if (n>k && data[k]!=' ') return 0;
    if (n<=k || n>TELNETTY_FINGERPRINT_MAX_HELLO) return -1;
    telnetty__fp_json_t j={data+k+1u,data+n};
    char name[TELNETTY_FINGERPRINT_MAX_NAME]="",version[TELNETTY_FINGERPRINT_MAX_NAME]="";
    bool have_name=false,have_version=false;
    if (!telnetty__fp_take(&j,'{')) return -1;
    do {
        char key[TELNETTY_FINGERPRINT_MAX_NAME]; bool valid;
        if (!telnetty__fp_string(&j,key,&valid)||!telnetty__fp_take(&j,':')) return -1;
        size_t len=strlen(key);
        bool client=valid&&len==6u&&telnetty__fp_equal(key,"client",6u);
        bool ver=valid&&len==7u&&telnetty__fp_equal(key,"version",7u);
        if(client||ver) {
            if((client?have_name:have_version)||!telnetty__fp_string(&j,client?name:version,&valid)||!valid)
                return -1;
            if(client) have_name=true; else have_version=true;
        } else if (!telnetty__fp_value(&j,0)) return -1;
        if(telnetty__fp_take(&j,'}')) {
            telnetty__fp_ws(&j);
            if(j.p!=j.end || !have_name || !*name) return -1;
            return telnetty_fingerprint_observe_hello(s,name,strlen(name),version,strlen(version));
        }
    } while(telnetty__fp_take(&j,','));
    return -1;
}

/* Compose with terminal watch after the typed handler. Emulation (the
 * second MTTS response) is never used as a client identity. Legacy TTYPE
 * can be supplied explicitly via observe_ttype by the application.
 * NULL/unterminated/truncated input is rejected or ignored conservatively.
 * Owner only; borrowed snapshot, no overlap. */
static inline int telnetty_fingerprint_observe_terminal(telnetty_fingerprint_state_t* s,
    const telnetty_terminal_snapshot_t* t) {
    if (!s || !t) return -1;
    if (t->type_truncated || t->type_status==TELNETTY_TERM_UNAVAILABLE)
        return telnetty_fingerprint_observe_ttype(s,NULL,0);
    const char* p=t->client;
    const char* end=(const char*)memchr(p,0,sizeof(t->client));
    if (!end) return -1;
    return telnetty_fingerprint_observe_ttype(s,p,(size_t)(end-p));
}
/* Borrow until next owner update/reset; NULL state returns NULL.
 * Caller may copy the pointer-free snapshot by value across threads
 * after synchronization. No concurrent mutation. */
static inline const telnetty_client_fingerprint_t* telnetty_fingerprint_get(
    const telnetty_fingerprint_state_t* s) { return s?&s->current:NULL; }

#ifdef __cplusplus
}
#endif
#endif
