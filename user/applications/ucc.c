#include "native_object.h"

enum { WORD=256,INTEGER,STRING,EQ,NE,LE,GE,AND,OR,SHL,SHR,
       FUNCTIONS=64,CALLS=512,LOCALS=48,MAX_DEPTH=48,NAME=32,LOCAL_REGS=6,TEMP_REGS=4,
       SAVED_REGS=LOCAL_REGS+TEMP_REGS };
struct token { const char *text;size_t size;uint32_t value;int kind;unsigned line; };
struct function { char name[NAME];size_t at;unsigned argc;bool defined; };
struct call { size_t at;unsigned fn,argc,line; };
struct local { char name[NAME];unsigned depth; };
struct compiler {
    struct native_image image;
    struct obj_output object;
    uint16_t lines[NATIVE_SECTION_MAX/4];
    struct function functions[FUNCTIONS];
    struct call calls[CALLS];
    struct local locals[LOCALS];
    struct token token;
    const char *p,*error;
    uint32_t known_value;
    unsigned line,error_line,function_count,call_count,local_count,scope,depth,live_temps;
    bool relocatable,optimize,known,returns;
};

struct mark { size_t text,ro;unsigned calls,relocs,symbols; };
static struct mark mark(const struct compiler *c)
{ return (struct mark){c->image.size[NATIVE_TEXT],c->image.size[NATIVE_RO],c->call_count,c->object.relocs,c->object.symbols}; }

static void rewind_code(struct compiler *c,struct mark point)
{
    c->image.size[NATIVE_TEXT]=point.text;c->image.size[NATIVE_RO]=point.ro;
    c->call_count=point.calls;c->object.relocs=point.relocs;c->object.symbols=point.symbols;
}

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
{
    size_t at=here(c);
    if (!native_insn(&c->image,code)) { return fail(c,"generated text is too large"); }
    c->lines[at/4]=(uint16_t)c->token.line;return true;
}

static bool literal(struct compiler *c,unsigned reg,bool wide,uint64_t value)
{
    size_t at=here(c);
    if (!native_mov(&c->image,reg,wide,value)) { return fail(c,"generated text is too large"); }
    for (;at<here(c);at+=4) { c->lines[at/4]=(uint16_t)c->token.line; }
    return true;
}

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
static bool mov_reg(struct compiler *c,unsigned to,unsigned from)
{ return to==from || emit(c,0x2a0003e0U|from<<16|to); }
static bool local_load(struct compiler *c,unsigned slot)
{ return c->optimize && slot<LOCAL_REGS ? mov_reg(c,0,19+slot) : emit(c,0xb94003a0U|slot<<10); }
static bool local_store(struct compiler *c,unsigned slot,unsigned reg)
{ return c->optimize && slot<LOCAL_REGS ? mov_reg(c,19+slot,reg) : emit(c,0xb90003a0U|slot<<10|reg); }

static bool known_literal(struct compiler *c,uint32_t value)
{
    c->known=true;c->known_value=value;
    return literal(c,0,false,value);
}

static bool add_reloc(struct compiler *c,unsigned index,unsigned type,int64_t addend)
{
    if (c->object.relocs==OBJ_RELOCS) { return fail(c,"too many relocations"); }
    c->object.reloc[c->object.relocs++]=(struct obj_reloc){(uint32_t)here(c),(uint16_t)index,(uint16_t)type,NATIVE_TEXT,addend};
    return true;
}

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
        if (c->relocatable) {
            if (!add_reloc(c,0,OBJ_ADR,(int64_t)at) || !emit(c,0x10000000U)) { return false; }
        } else if (!literal(c,0,true,native_address(&c->image,NATIVE_RO,at))) { return false; }
        if (!literal(c,1,true,bytes) || !literal(c,8,true,UOS_SYS_WRITE) || !emit(c,0xd4000001U)) { return false; }
        at+=bytes;
    }
    return true;
}

static bool primary(struct compiler *c)
{
    c->known=false;
    if (c->token.kind==INTEGER) {
        uint32_t n=c->token.value;
        next(c);
        return known_literal(c,n);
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
        bool ok=expression(c,1) && need(c,')') && push(c) &&
            emit(c,0x910003e0U) && literal(c,1,true,1) && literal(c,8,true,UOS_SYS_WRITE) &&
            emit(c,0xd4000001U) && emit(c,0xf100041fU) && pop(c,0) &&
            emit(c,0x53001c00U) && emit(c,0x5a9f0000U);
        c->known=false;return ok;
    }
    unsigned argc=0;
    if (!take(c,')')) {
        do {
            if (argc++==4 || !expression(c,1) || !push(c)) { return fail(c,"invalid call arguments"); }
        } while (take(c,','));
        if (!need(c,')')) { return false; }
    }
    for (unsigned i=argc;i>0;--i) { if (!pop(c,i-1)) { return false; } }
    c->known=false;
    return call_fn(c,name,argc);
}

static bool unary(struct compiler *c)
{
    int op=c->token.kind;
    if (op!='-' && op!='+' && op!='~' && op!='!') { return primary(c); }
    next(c);
    struct mark start=mark(c);
    if (!expression(c,11)) { return false; }
    if (op=='+') { return true; }
    if (c->known) {
        uint32_t n=c->known_value,value=op=='-' ? 0-n : op=='~' ? ~n : !n;
        if (c->optimize) { rewind_code(c,start);return known_literal(c,value); }
        c->known_value=value;
    }
    if (op=='-') { return emit(c,0x4b0003e0U); }
    if (op=='~') { return emit(c,0x2a2003e0U); }
    return emit(c,0x7100001fU) && emit(c,0x1a9f17e0U);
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

static bool binary_instruction(struct compiler *c,int op,unsigned dst,unsigned lhs,unsigned rhs)
{
    uint32_t regs=rhs<<16|lhs<<5|dst;
    switch (op) {
    case '+':return emit(c,0x0b000000U|regs);
    case '-':return emit(c,0x4b000000U|regs);
    case '*':return emit(c,0x1b007c00U|regs);
    case '/':return emit(c,0x1ac00c00U|regs);
    case '%':return emit(c,0x1ac00c02U|rhs<<16|lhs<<5) && emit(c,0x1b008040U|rhs<<16|lhs<<10|dst);
    case '&':return emit(c,0x0a000000U|regs);
    case '|':return emit(c,0x2a000000U|regs);
    case '^':return emit(c,0x4a000000U|regs);
    case SHL:return emit(c,0x1ac02000U|regs);
    case SHR:return emit(c,0x1ac02800U|regs);
    default: {
        unsigned inverse=op==EQ ? 1 : op==NE ? 0 : op=='<' ? 10 : op=='>' ? 13 : op==LE ? 12 : 11;
        return emit(c,0x6b00001fU|rhs<<16|lhs<<5) && emit(c,0x1a9f07e0U|inverse<<12|dst);
    }
    }
}

static bool binary(struct compiler *c,int op,unsigned reg)
{ return reg ? binary_instruction(c,op,0,reg,0) : pop(c,1) && binary_instruction(c,op,0,1,0); }

static uint32_t fold(int op,uint32_t a,uint32_t b)
{
    int64_t x=(int32_t)a,y=(int32_t)b;
    switch (op) {
    case '+':return a+b;
    case '-':return a-b;
    case '*':return a*b;
    case '/':return y ? (uint32_t)(x/y) : 0;
    case '%':return y ? (uint32_t)(x%y) : a;
    case '&':return a&b;
    case '|':return a|b;
    case '^':return a^b;
    case SHL:return a<<(b&31);
    case SHR:return (uint32_t)((int32_t)a>>(b&31));
    case EQ:return a==b;
    case NE:return a!=b;
    case '<':return x<y;
    case '>':return x>y;
    case LE:return x<=y;
    default:return x>=y;
    }
}

/* Single-assignment values for side-effect-free integer expressions. Calls
 * and short-circuit expressions use the control-flow emitter below. */
enum { IR_LIMIT=128,IR_CONST=500,IR_LOCAL,IR_NEG,IR_NOT,IR_INV,IR_REGS=7 };
struct value {
    uint32_t literal;
    uint16_t op,left,right,last;
    uint8_t reg;
    bool live;
};
struct expression_ir { struct value values[IR_LIMIT];unsigned count; };

static int ir_add(struct expression_ir *ir,unsigned op,unsigned a,unsigned b,uint32_t literal)
{
    if (ir->count==IR_LIMIT) { return -1; }
    unsigned n=ir->count++;
    ir->values[n]=(struct value){literal,(uint16_t)op,(uint16_t)a,(uint16_t)b,(uint16_t)n,0,false};
    return (int)n;
}

static int ir_parse(struct compiler *c,struct expression_ir *ir,unsigned min,unsigned depth)
{
    if (depth==MAX_DEPTH || c->error) { return -1; }
    int left,first=c->token.kind;
    if (first==INTEGER) {
        left=ir_add(ir,IR_CONST,0,0,c->token.value);next(c);
    } else if (take(c,'(')) {
        left=ir_parse(c,ir,1,depth+1);
        if (left<0 || !take(c,')')) { return -1; }
    } else if (first=='+' || first=='-' || first=='~' || first=='!') {
        next(c);left=ir_parse(c,ir,11,depth+1);
        if (left<0) { return -1; }
        if (first!='+') {
            const struct value *v=&ir->values[left];
            unsigned op=first=='-' ? IR_NEG : first=='!' ? IR_NOT : IR_INV;
            uint32_t n=v->literal;
            left=v->op==IR_CONST ? ir_add(ir,IR_CONST,0,0,first=='-' ? 0-n : first=='!' ? !n : ~n) :
                ir_add(ir,op,(unsigned)left,(unsigned)left,0);
        }
    } else {
        char name[NAME];
        if (first!=WORD || c->token.size>=sizeof(name)) { return -1; }
        memcpy(name,c->token.text,c->token.size);name[c->token.size]=0;
        int slot=lookup_local(c,name);
        if (slot<0) { return -1; }
        next(c);
        if (c->token.kind=='(') { return -1; }
        left=ir_add(ir,IR_LOCAL,0,0,(unsigned)slot);
    }
    while (left>=0 && priority(c->token.kind)>=min) {
        int op=c->token.kind;
        if (op==AND || op==OR) { return -1; }
        next(c);
        int right=ir_parse(c,ir,priority(op)+1,depth+1);
        if (right<0) { return -1; }
        const struct value *a=&ir->values[left],*b=&ir->values[right];
        left=a->op==IR_CONST && b->op==IR_CONST ? ir_add(ir,IR_CONST,0,0,fold(op,a->literal,b->literal)) :
            ir_add(ir,(unsigned)op,(unsigned)left,(unsigned)right,0);
    }
    return left;
}

static bool ir_registers(struct expression_ir *ir,unsigned root)
{
    ir->values[root].live=true;
    for (unsigned i=root+1;i>0;) {
        struct value *v=&ir->values[--i];
        if (!v->live || v->op==IR_CONST || v->op==IR_LOCAL) { continue; }
        struct value *a=&ir->values[v->left],*b=&ir->values[v->right];
        a->live=b->live=true;
        if (a->last<i) { a->last=(uint16_t)i; }
        if (b->last<i) { b->last=(uint16_t)i; }
    }
    unsigned end[IR_REGS]={0};
    for (unsigned i=0;i<=root;++i) {
        struct value *v=&ir->values[i];
        if (!v->live) { continue; }
        unsigned reg=0;
        while (reg<IR_REGS && end[reg]>i) { ++reg; }
        if (reg==IR_REGS) { return false; }
        v->reg=(uint8_t)(9+reg);end[reg]=v->last;
    }
    return true;
}

/* Failed speculation restores the lexer before the fallback emitter. Values
 * that outlive the register set use the existing stack-spilling backend. */
static __attribute__((noinline)) int ir_expression(struct compiler *c,unsigned min)
{
    struct expression_ir ir;
    ir.count=0;
    struct token saved=c->token;
    const char *p=c->p,*error=c->error;
    unsigned line=c->line,error_line=c->error_line;
    int root=ir_parse(c,&ir,min,0);
    if (root<0 || c->error || !ir_registers(&ir,(unsigned)root)) {
        c->token=saved;c->p=p;c->line=line;c->error=error;c->error_line=error_line;return 0;
    }
    struct value *last=&ir.values[root];
    if (last->op==IR_CONST) { return known_literal(c,last->literal) ? 1 : -1; }
    c->known=false;
    for (int i=0;i<=root;++i) {
        const struct value *v=&ir.values[i];
        if (!v->live) { continue; }
        unsigned target=i==root ? 0 : v->reg;
        if (v->op==IR_CONST) {
            if (!literal(c,target,false,v->literal)) { return -1; }
        } else if (v->op==IR_LOCAL) {
            if (v->literal<LOCAL_REGS) {
                if (!mov_reg(c,target,19+v->literal)) { return -1; }
            } else if (!emit(c,0xb94003a0U|v->literal<<10|target)) { return -1; }
        } else {
            const struct value *a=&ir.values[v->left],*b=&ir.values[v->right];
            bool ok;
            if (v->op==IR_NEG) { ok=emit(c,0x4b0003e0U|b->reg<<16|target); }
            else if (v->op==IR_INV) { ok=emit(c,0x2a2003e0U|b->reg<<16|target); }
            else if (v->op==IR_NOT) { ok=emit(c,0x7100001fU|b->reg<<5) && emit(c,0x1a9f17e0U|target); }
            else { ok=binary_instruction(c,v->op,target,a->reg,b->reg); }
            if (!ok) { return -1; }
        }
    }
    return 1;
}

static bool expression_body(struct compiler *c,unsigned min)
{
    struct mark start=mark(c);
    if (!unary(c)) { return false; }
    unsigned prec;
    while ((prec=priority(c->token.kind))>=min && !c->error) {
        int op=c->token.kind;
        bool left_known=c->known;
        uint32_t left=c->known_value;
        next(c);
        if (op==AND || op==OR) {
            if (c->optimize && left_known && ((op==OR)==(left!=0))) {
                if (!expression(c,prec+1)) { return false; }
                rewind_code(c,start);
                if (!known_literal(c,op==OR)) { return false; }
                continue;
            }
            if (!emit(c,0x7100001fU) || !emit(c,0x1a9f07e0U)) { return false; }
            size_t test=here(c);
            if (!emit(c,0) || !expression(c,prec+1) || !emit(c,0x7100001fU) ||
                !emit(c,0x1a9f07e0U) || !condition(c,test,here(c),op==OR)) { return false; }
            c->known=c->known && left_known;
            if (c->known) { c->known_value=op==OR ? left || c->known_value : left && c->known_value; }
        } else {
            unsigned reg=c->optimize && c->live_temps<TEMP_REGS ? 19+LOCAL_REGS+c->live_temps : 0;
            if (!(reg ? mov_reg(c,reg,0) : push(c))) { return false; }
            ++c->live_temps;
            bool ok=expression(c,prec+1);
            --c->live_temps;
            if (!ok) { return false; }
            c->known=c->known && left_known;
            if (c->known) {
                c->known_value=fold(op,left,c->known_value);
                if (c->optimize) {
                    rewind_code(c,start);
                    if (!known_literal(c,c->known_value)) { return false; }
                    continue;
                }
            }
            if (!binary(c,op,reg)) { return false; }
        }
    }
    return !c->error;
}

static bool expression(struct compiler *c,unsigned min)
{
    if (c->depth==MAX_DEPTH) { return fail(c,"expression or statement nesting is too deep"); }
    ++c->depth;
    int optimized=c->optimize ? ir_expression(c,min) : 0;
    bool ok=optimized ? optimized>0 : expression_body(c,min);
    --c->depth;
    return ok;
}

static bool restore_return(struct compiler *c)
{
    if (c->optimize) {
        for (unsigned i=0;i<SAVED_REGS;++i) {
            if (!emit(c,0xf94003a0u|((LOCALS*4/8+i)<<10)|(19+i))) { return false; }
        }
    }
    return emit(c,0x910003ffU|((LOCALS*4U+(c->optimize ? SAVED_REGS*8U : 0))<<10)) &&
        emit(c,0xa8c17bfdU) && emit(c,0xd65f03c0U);
}

static bool block(struct compiler *c)
{
    unsigned base=c->local_count;
    bool terminated=false;
    ++c->scope;
    while (c->token.kind!='}') {
        struct mark before=mark(c);
        if (!c->token.kind || !statement(c)) { return fail(c,"invalid or unterminated block"); }
        if (terminated && c->optimize) { rewind_code(c,before); }
        terminated|=c->returns;
    }
    next(c);
    c->local_count=base;
    --c->scope;
    c->returns=terminated;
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
        c->returns=true;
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
            c->returns=false;
            return emit(c,0) && jump(c,back,start) && condition(c,test,here(c),false);
        }
        if (keyword(c,"else")) {
            next(c);
            size_t skip=here(c);
            bool then_returns=c->returns;
            bool ok=emit(c,0) && condition(c,test,here(c),false) && statement(c) && jump(c,skip,here(c));
            c->returns=then_returns && c->returns;
            return ok;
        }
        c->returns=false;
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
    c->returns=false;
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
    if (take(c,';')) { return true; }
    f->defined=true;
    f->at=here(c);
    if (!emit(c,0xa9bf7bfdU) || !emit(c,0xd10003ffU|((LOCALS*4U+(c->optimize ? SAVED_REGS*8U : 0))<<10)) ||
        !emit(c,0x910003fdU) || !need(c,'{')) { return false; }
    if (c->optimize) {
        for (unsigned i=0;i<SAVED_REGS;++i) {
            if (!emit(c,0xf90003a0u|((LOCALS*4/8+i)<<10)|(19+i))) { return false; }
        }
    }
    for (unsigned i=0;i<f->argc;++i) { if (!local_store(c,i,i)) { return false; } }
    c->scope=0;
    return block(c) && ((c->optimize && c->returns) || (literal(c,0,false,0) && restore_return(c)));
}

static bool compile(struct compiler *c,const char *source)
{
    c->p=source;
    c->line=1;
    next(c);
    if (c->relocatable) {
        c->object.symbol[c->object.symbols++]=(struct obj_symbol){.name=".rodata",.section=NATIVE_RO};
    } else if (!call_fn(c,"main",0) || !literal(c,8,true,UOS_SYS_EXIT) || !emit(c,0xd4000001U)) { return false; }
    while (c->token.kind && !c->error) { if (!function(c)) { return false; } }
    if (c->relocatable) {
        unsigned index[FUNCTIONS]={0};
        for (unsigned i=0;i<c->function_count;++i) {
            const struct function *f=&c->functions[i];
            bool used=f->defined;
            for (unsigned j=0;j<c->call_count && !used;++j) { used=c->calls[j].fn==i; }
            if (!used) { continue; }
            index[i]=c->object.symbols++;
            struct obj_symbol *symbol=&c->object.symbol[index[i]];
            strcpy(symbol->name,f->name);symbol->section=f->defined ? NATIVE_TEXT : OBJ_UNDEF;
            symbol->value=f->at;symbol->global=true;
        }
        for (unsigned i=0;i<c->call_count;++i) {
            const struct call *call=&c->calls[i];
            const struct function *f=&c->functions[call->fn];
            if (f->defined && f->argc!=call->argc) { return fail(c,"wrong argument count"); }
            if (c->object.relocs==OBJ_RELOCS) { return fail(c,"too many relocations"); }
            c->object.reloc[c->object.relocs++]=(struct obj_reloc){(uint32_t)call->at,(uint16_t)index[call->fn],OBJ_CALL,NATIVE_TEXT,0};
            dev_le(c->image.data[NATIVE_TEXT]+call->at,0x94000000U,4);
        }
        return !c->error;
    }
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
    char input[DEV_PATH],output[DEV_PATH],arg[DEV_PATH],map[DEV_PATH]={0};
    static struct compiler c;
    c.optimize=true;
    unsigned first=1;
    for (;first<uos_argc();++first) {
        if (uos_arg(first,arg,sizeof(arg))<=0) { return 2; }
        if (!strcmp(arg,"-c")) { c.relocatable=true; }
        else if (!strcmp(arg,"-O0")) { c.optimize=false; }
        else if (!strcmp(arg,"-g")) {
            if (uos_arg(++first,map,sizeof(map))<=0 || !dev_data_path(map)) { return 2; }
        }
        else { break; }
    }
    if (uos_argc()!=first+3 || uos_arg(first,input,sizeof(input))<=0 || uos_arg(first+1,output,sizeof(output))<=0 ||
        strcmp(output,"-o") || uos_arg(first+2,output,sizeof(output))<=0 || !dev_data_path(output) ||
        (*map && (c.relocatable || !strcmp(map,input) || !strcmp(map,output)))) {
        uos_puts("Usage: ucc [-c] [-O0] [-g /data/MAP] SOURCE -o /data/OUTPUT\n");
        return 2;
    }
    size_t bytes;
    char *source=dev_source(input,DEV_SOURCE_MAX,&bytes);
    if (!source) { uos_puts("ucc: cannot read source\n");return 1; }
    bool ok=compile(&c,source);
    if (!ok) { printf("ucc: line %u: %s\n",c.error_line,c.error ? c.error : "compilation failed"); }
    else if (!(c.relocatable ? native_object(&c.image,&c.object,output) : native_elf(&c.image,0,output))) {
        uos_puts("ucc: cannot publish ELF\n");ok=false;
    }
    else if (*map && !native_debug_map(&c.image,c.lines,map)) { uos_puts("ucc: cannot publish line map\n");ok=false; }
    free(source);
    return ok ? 0 : 1;
}
