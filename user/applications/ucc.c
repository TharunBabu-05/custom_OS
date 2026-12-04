#include "native_dev.h"

enum { WORD=256,INTEGER,STRING,EQ,NE,LE,GE,AND,OR,SHL,SHR,
       FUNCTIONS=64,CALLS=512,LOCALS=48,MAX_DEPTH=48,NAME=32 };
struct token { const char *text;size_t size;uint32_t value;int kind;unsigned line; };
struct function { char name[NAME];size_t at;unsigned argc;bool defined; };
struct call { size_t at;unsigned fn,argc,line; };
struct local { char name[NAME];unsigned depth; };
struct compiler {
    struct native_image image;
    struct function functions[FUNCTIONS];
    struct call calls[CALLS];
    struct local locals[LOCALS];
    struct token token;
    const char *p,*error;
    unsigned line,error_line,function_count,call_count,local_count,scope,depth;
};

static bool fail(struct compiler *c,const char *message)
{
    if (!c->error) { c->error=message;c->error_line=c->token.line; }
    return false;
}

static void next(struct compiler *c)
{
    const char *p=c->p;
    for (;;) {
        if (isspace(*p)) { if (*p++=='\n') { ++c->line; } }
        else if (p[0]=='/' && p[1]=='/') { while (*p && *p!='\n') { ++p; } }
        else if (p[0]=='/' && p[1]=='*') {
            p+=2;
            while (*p && !(p[0]=='*' && p[1]=='/')) { if (*p++=='\n') { ++c->line; } }
            if (!*p) { fail(c,"unterminated comment");break; }
            p+=2;
        } else { break; }
    }
    struct token t={.text=p,.line=c->line,.kind=(unsigned char)*p};
    if (!*p) { c->token=t;c->p=p;return; }
    if (isalpha(*p) || *p=='_') {
        t.kind=WORD;
        while (isalnum(*p) || *p=='_') { ++p; }
    } else if (isdigit(*p)) {
        unsigned base=10;
        if (p[0]=='0' && (p[1]=='x' || p[1]=='X')) { p+=2;base=16; }
        const char *digits=p;
        while (isxdigit(*p)) {
            unsigned d=isdigit(*p) ? (unsigned)(*p-'0') : (unsigned)(tolower(*p)-'a'+10);
            if (d>=base) { break; }
            if (t.value>(UINT32_MAX-d)/base) { fail(c,"integer literal exceeds 32 bits"); }
            t.value=t.value*base+d;
            ++p;
        }
        if (p==digits || isalnum(*p) || *p=='_') { fail(c,"invalid integer literal"); }
        t.kind=INTEGER;
    } else if (*p=='"') {
        t.kind=STRING;
        ++p;
        while (*p && *p!='\n' && *p!='"') {
            if (*p=='\\' && p[1] && p[1]!='\n') { ++p; }
            ++p;
        }
        if (*p=='"') { ++p; }
        else { fail(c,"unterminated string"); }
    } else {
        static const char *const pairs[]={"==","!=","<=",">=","&&","||","<<",">>"};
        for (unsigned i=0;i<sizeof(pairs)/sizeof(*pairs);++i) {
            if (!strncmp(p,pairs[i],2)) { t.kind=EQ+(int)i;++p;break; }
        }
        ++p;
    }
    t.size=(size_t)(p-t.text);
    c->p=p;
    c->token=t;
}

static bool keyword(const struct compiler *c,const char *word)
{ return c->token.kind==WORD && strlen(word)==c->token.size && !memcmp(c->token.text,word,c->token.size); }

static bool take(struct compiler *c,int kind)
{
    if (c->token.kind!=kind) { return false; }
    next(c);
    return true;
}

static bool need(struct compiler *c,int kind)
{ return take(c,kind) || fail(c,"unexpected token"); }

static bool name_token(struct compiler *c,char name[NAME])
{
    if (c->token.kind!=WORD || c->token.size>=NAME || keyword(c,"int") || keyword(c,"void") ||
        keyword(c,"return") || keyword(c,"if") || keyword(c,"else") || keyword(c,"while")) {
        return fail(c,"expected identifier");
    }
    memcpy(name,c->token.text,c->token.size);
    name[c->token.size]=0;
    next(c);
    return true;
}

static size_t here(const struct compiler *c) { return c->image.size[NATIVE_TEXT]; }

static bool emit(struct compiler *c,uint32_t code)
{ return native_insn(&c->image,code) || fail(c,"generated text is too large"); }

static bool literal(struct compiler *c,unsigned reg,bool wide,uint64_t value)
{ return native_mov(&c->image,reg,wide,value) || fail(c,"generated text is too large"); }

static bool branch(struct compiler *c,size_t at,size_t dest,uint32_t code,unsigned bits,unsigned shift)
{
    uint32_t field;
    if (!native_relative((int64_t)dest-(int64_t)at,bits,2,&field)) { return fail(c,"branch out of range"); }
    dev_le(c->image.data[NATIVE_TEXT]+at,code|field<<shift,4);
    return true;
}

static bool jump(struct compiler *c,size_t at,size_t dest)
{ return branch(c,at,dest,0x14000000U,26,0); }

static bool condition(struct compiler *c,size_t at,size_t dest,bool nonzero)
{ return branch(c,at,dest,nonzero ? 0x35000000U : 0x34000000U,19,5); }

static bool push(struct compiler *c) { return emit(c,0xb81f0fe0U); } /* str w0,[sp,#-16]! */
static bool pop(struct compiler *c,unsigned reg) { return emit(c,0xb84107e0U|reg); } /* ldr wN,[sp],#16 */
static bool local_load(struct compiler *c,unsigned slot)
{ return emit(c,0xb94003a0U|slot<<10); }
static bool local_store(struct compiler *c,unsigned slot,unsigned reg)
{ return emit(c,0xb90003a0U|slot<<10|reg); }

static int lookup_local(const struct compiler *c,const char *name)
{
    for (unsigned i=c->local_count;i>0;--i) {
        if (!strcmp(c->locals[i-1].name,name)) { return (int)i-1; }
    }
    return -1;
}

static bool add_local(struct compiler *c,const char *name)
{
    int old=lookup_local(c,name);
    if ((old>=0 && c->locals[old].depth==c->scope) || c->local_count==LOCALS) {
        return fail(c,"duplicate or too many local variables");
    }
    struct local *l=&c->locals[c->local_count++];
    strcpy(l->name,name);
    l->depth=c->scope;
    return true;
}

static int fn_index(struct compiler *c,const char *name)
{
    for (unsigned i=0;i<c->function_count;++i) {
        if (!strcmp(c->functions[i].name,name)) { return (int)i; }
    }
    if (c->function_count==FUNCTIONS) { fail(c,"too many functions");return -1; }
    strcpy(c->functions[c->function_count].name,name);
    return (int)c->function_count++;
}

static bool call_fn(struct compiler *c,const char *name,unsigned argc)
{
    int fn=fn_index(c,name);
    if (fn<0 || c->call_count==CALLS) { return fail(c,"too many function calls"); }
    c->calls[c->call_count++]=(struct call){here(c),(unsigned)fn,argc,c->token.line};
    return emit(c,0);
}

static bool expression(struct compiler *,unsigned);
static bool statement(struct compiler *);

static bool output_string(struct compiler *c)
{
    if (c->token.kind!=STRING) { return fail(c,"puts requires a string literal"); }
    size_t at=c->image.size[NATIVE_RO];
    const char *p=c->token.text+1,*end=c->token.text+c->token.size-1;
    while (p<end) {
        unsigned char byte=(unsigned char)*p++;
        if (byte=='\\') {
            byte=(unsigned char)*p++;
            if (byte=='n') { byte='\n'; }
            else if (byte=='t') { byte='\t'; }
            else if (byte=='r') { byte='\r'; }
            else if (byte!='"' && byte!='\\') { return fail(c,"unsupported string escape"); }
        }
        if (!native_emit(&c->image,NATIVE_RO,&byte,1)) { return fail(c,"string section is too large"); }
    }
    unsigned char nl='\n';
    if (!native_emit(&c->image,NATIVE_RO,&nl,1)) { return fail(c,"string section is too large"); }
    next(c);
    if (!need(c,')')) { return false; }
    size_t used=c->image.size[NATIVE_RO];
    while (at<used) {
        size_t bytes=used-at>512 ? 512 : used-at;
        if (!literal(c,0,true,native_address(&c->image,NATIVE_RO,at)) ||
            !literal(c,1,true,bytes) || !literal(c,8,true,UOS_SYS_WRITE) || !emit(c,0xd4000001U)) { return false; }
        at+=bytes;
    }
    return true;
}

static bool primary(struct compiler *c)
{
    if (c->token.kind==INTEGER) {
        uint32_t n=c->token.value;
        next(c);
        return literal(c,0,false,n);
    }
    if (take(c,'(')) { return expression(c,1) && need(c,')'); }
    char name[NAME];
    if (!name_token(c,name)) { return false; }
    int slot=lookup_local(c,name);
    if (!take(c,'(')) {
        return slot>=0 ? local_load(c,(unsigned)slot) : fail(c,"unknown local variable");
    }
    if (slot>=0) { return fail(c,"integer variable is not callable"); }
    if (!strcmp(name,"puts")) { return output_string(c); }
    if (!strcmp(name,"putchar")) {
        return expression(c,1) && need(c,')') && push(c) &&
            emit(c,0x910003e0U) && literal(c,1,true,1) && literal(c,8,true,UOS_SYS_WRITE) &&
            emit(c,0xd4000001U) && emit(c,0xf100041fU) && pop(c,0) &&
            emit(c,0x53001c00U) && emit(c,0x5a9f0000U);
    }
    unsigned argc=0;
    if (!take(c,')')) {
        do {
            if (argc++==4 || !expression(c,1) || !push(c)) { return fail(c,"invalid call arguments"); }
        } while (take(c,','));
        if (!need(c,')')) { return false; }
    }
    for (unsigned i=argc;i>0;--i) { if (!pop(c,i-1)) { return false; } }
    return call_fn(c,name,argc);
}

static bool unary(struct compiler *c)
{
    if (take(c,'-')) { return expression(c,11) && emit(c,0x4b0003e0U); }
    if (take(c,'+')) { return expression(c,11); }
    if (take(c,'~')) { return expression(c,11) && emit(c,0x2a2003e0U); }
    if (take(c,'!')) { return expression(c,11) && emit(c,0x7100001fU) && emit(c,0x1a9f17e0U); }
    return primary(c);
}

static unsigned priority(int kind)
{
    switch (kind) {
    case OR:return 1;
    case AND:return 2;
    case '|':return 3;
    case '^':return 4;
    case '&':return 5;
    case EQ:case NE:return 6;
    case '<':case '>':case LE:case GE:return 7;
    case SHL:case SHR:return 8;
    case '+':case '-':return 9;
    case '*':case '/':case '%':return 10;
    default:return 0;
    }
}

static bool binary(struct compiler *c,int op)
{
    if (!pop(c,1)) { return false; }
    switch (op) {
    case '+':return emit(c,0x0b000020U);
    case '-':return emit(c,0x4b000020U);
    case '*':return emit(c,0x1b007c20U);
    case '/':return emit(c,0x1ac00c20U);
    case '%':return emit(c,0x1ac00c22U) && emit(c,0x1b008440U);
    case '&':return emit(c,0x0a000020U);
    case '|':return emit(c,0x2a000020U);
    case '^':return emit(c,0x4a000020U);
    case SHL:return emit(c,0x1ac02020U);
    case SHR:return emit(c,0x1ac02820U);
    default: {
        unsigned inverse=op==EQ ? 1 : op==NE ? 0 : op=='<' ? 10 : op=='>' ? 13 : op==LE ? 12 : 11;
        return emit(c,0x6b00003fU) && emit(c,0x1a9f07e0U|inverse<<12);
    }
    }
}

static bool expression_body(struct compiler *c,unsigned min)
{
    if (!unary(c)) { return false; }
    unsigned prec;
    while ((prec=priority(c->token.kind))>=min && !c->error) {
        int op=c->token.kind;
        next(c);
        if (op==AND || op==OR) {
            if (!emit(c,0x7100001fU) || !emit(c,0x1a9f07e0U)) { return false; }
            size_t test=here(c);
            if (!emit(c,0) || !expression(c,prec+1) || !emit(c,0x7100001fU) ||
                !emit(c,0x1a9f07e0U) || !condition(c,test,here(c),op==OR)) { return false; }
        } else if (!push(c) || !expression(c,prec+1) || !binary(c,op)) { return false; }
    }
    return !c->error;
}

static bool expression(struct compiler *c,unsigned min)
{
    if (c->depth==MAX_DEPTH) { return fail(c,"expression or statement nesting is too deep"); }
    ++c->depth;
    bool ok=expression_body(c,min);
    --c->depth;
    return ok;
}

static bool restore_return(struct compiler *c)
{
    return emit(c,0x910003ffU|LOCALS*4U<<10) &&
        emit(c,0xa8c17bfdU) && emit(c,0xd65f03c0U);
}

static bool block(struct compiler *c)
{
    unsigned base=c->local_count;
    ++c->scope;
    while (c->token.kind!='}') {
        if (!c->token.kind || !statement(c)) { return fail(c,"invalid or unterminated block"); }
    }
    next(c);
    c->local_count=base;
    --c->scope;
    return true;
}

static bool declaration(struct compiler *c)
{
    next(c);
    char name[NAME];
    if (!name_token(c,name)) { return false; }
    if (take(c,'=')) {
        if (!expression(c,1)) { return false; }
    } else if (!literal(c,0,false,0)) { return false; }
    return need(c,';') && add_local(c,name) && local_store(c,c->local_count-1,0);
}

static bool statement_body(struct compiler *c)
{
    if (take(c,'{')) { return block(c); }
    if (take(c,';')) { return true; }
    if (keyword(c,"int")) { return declaration(c); }
    if (keyword(c,"return")) {
        next(c);
        return expression(c,1) && need(c,';') && restore_return(c);
    }
    bool loop=keyword(c,"while");
    if (loop || keyword(c,"if")) {
        next(c);
        size_t start=here(c);
        if (!need(c,'(') || !expression(c,1) || !need(c,')')) { return false; }
        size_t test=here(c);
        if (!emit(c,0) || !statement(c)) { return false; }
        if (loop) {
            size_t back=here(c);
            return emit(c,0) && jump(c,back,start) && condition(c,test,here(c),false);
        }
        if (keyword(c,"else")) {
            next(c);
            size_t skip=here(c);
            return emit(c,0) && condition(c,test,here(c),false) && statement(c) && jump(c,skip,here(c));
        }
        return condition(c,test,here(c),false);
    }
    if (c->token.kind==WORD) {
        struct token saved=c->token;
        const char *resume=c->p;
        unsigned line=c->line;
        next(c);
        if (take(c,'=')) {
            char name[NAME];
            if (saved.size>=sizeof(name)) { return fail(c,"invalid assignment"); }
            memcpy(name,saved.text,saved.size);
            name[saved.size]=0;
            int slot=lookup_local(c,name);
            return slot>=0 ? expression(c,1) && need(c,';') && local_store(c,(unsigned)slot,0)
                           : fail(c,"assignment to unknown local variable");
        }
        c->token=saved;
        c->p=resume;
        c->line=line;
    }
    return expression(c,1) && need(c,';');
}

static bool statement(struct compiler *c)
{
    if (c->depth==MAX_DEPTH) { return fail(c,"expression or statement nesting is too deep"); }
    ++c->depth;
    bool ok=statement_body(c);
    --c->depth;
    return ok;
}

static bool function(struct compiler *c)
{
    if (!keyword(c,"int")) { return fail(c,"expected int function definition"); }
    next(c);
    char name[NAME];
    if (!name_token(c,name) || !need(c,'(')) { return false; }
    int index=fn_index(c,name);
    if (index<0) { return false; }
    struct function *f=&c->functions[index];
    if (f->defined || !strcmp(name,"puts") || !strcmp(name,"putchar")) { return fail(c,"duplicate or reserved function"); }
    c->local_count=0;
    c->scope=1;
    if (keyword(c,"void")) { next(c);if (!need(c,')')) { return false; } }
    else if (!take(c,')')) {
        do {
            if (c->local_count==4 || !keyword(c,"int")) { return fail(c,"expected up to four int parameters"); }
            next(c);
            char parameter[NAME];
            if (!name_token(c,parameter) || !add_local(c,parameter)) { return false; }
        } while (take(c,','));
        if (!need(c,')')) { return false; }
    }
    f->argc=c->local_count;
    f->defined=true;
    f->at=here(c);
    if (!emit(c,0xa9bf7bfdU) || !emit(c,0xd10003ffU|LOCALS*4U<<10) ||
        !emit(c,0x910003fdU) || !need(c,'{')) { return false; }
    for (unsigned i=0;i<f->argc;++i) { if (!local_store(c,i,i)) { return false; } }
    c->scope=0;
    return block(c) && literal(c,0,false,0) && restore_return(c);
}

static bool compile(struct compiler *c,const char *source)
{
    c->p=source;
    c->line=1;
    next(c);
    if (!call_fn(c,"main",0) || !literal(c,8,true,UOS_SYS_EXIT) || !emit(c,0xd4000001U)) { return false; }
    while (c->token.kind && !c->error) { if (!function(c)) { return false; } }
    for (unsigned i=0;i<c->call_count && !c->error;++i) {
        const struct call *call=&c->calls[i];
        const struct function *f=&c->functions[call->fn];
        if (!f->defined || f->argc!=call->argc) {
            c->token.line=call->line;
            return fail(c,"undefined function or wrong argument count");
        }
        if (!branch(c,call->at,f->at,0x94000000U,26,0)) { return false; }
    }
    return !c->error;
}

int app_main(void)
{
    char input[DEV_PATH],output[DEV_PATH];
    if (uos_argc()!=4 || uos_arg(1,input,sizeof(input))<=0 || uos_arg(2,output,sizeof(output))<=0 ||
        strcmp(output,"-o") || uos_arg(3,output,sizeof(output))<=0 || !dev_data_path(output)) {
        uos_puts("Usage: ucc SOURCE -o /data/PROGRAM.ELF\n");
        return 2;
    }
    size_t bytes;
    char *source=dev_source(input,DEV_SOURCE_MAX,&bytes);
    static struct compiler c;
    if (!source) { uos_puts("ucc: cannot read source\n");return 1; }
    bool ok=compile(&c,source);
    if (!ok) { printf("ucc: line %u: %s\n",c.error_line,c.error ? c.error : "compilation failed"); }
    else if (!native_elf(&c.image,0,output)) { uos_puts("ucc: cannot publish ELF\n");ok=false; }
    free(source);
    return ok ? 0 : 1;
}
