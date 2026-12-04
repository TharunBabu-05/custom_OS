
#include "wasm_numeric.h"

struct wasm_numeric wasm_numeric_type(unsigned op)
{
    if (op>=0x45 && op<=0x5a) {
        return (struct wasm_numeric){op<0x50 ? WASM_I32 : WASM_I64,1+(op!=0x45 && op!=0x50),WASM_I32};
    }
    if (op>=0x5b && op<=0x66) { return (struct wasm_numeric){op<0x61 ? WASM_F32 : WASM_F64,2,WASM_I32}; }
    if (op>=0x67 && op<=0xa6) {
        unsigned type,relative;
        if (op<0x79) { type=WASM_I32;relative=op-0x67; }
        else if (op<0x8b) { type=WASM_I64;relative=op-0x79; }
        else if (op<0x99) { type=WASM_F32;relative=op-0x8b; }
        else { type=WASM_F64;relative=op-0x99; }
        return (struct wasm_numeric){type,1+(relative>=(op<0x8b ? 3u : 7u)),type};
    }
    static const uint8_t input[]={
        WASM_I64,WASM_F32,WASM_F32,WASM_F64,WASM_F64,WASM_I32,WASM_I32,WASM_F32,
        WASM_F32,WASM_F64,WASM_F64,WASM_I32,WASM_I32,WASM_I64,WASM_I64,WASM_F64,
        WASM_I32,WASM_I32,WASM_I64,WASM_I64,WASM_F32,WASM_F32,WASM_F64,WASM_I32,WASM_I64
    };
    static const uint8_t output[]={
        WASM_I32,WASM_I32,WASM_I32,WASM_I32,WASM_I32,WASM_I64,WASM_I64,WASM_I64,
        WASM_I64,WASM_I64,WASM_I64,WASM_F32,WASM_F32,WASM_F32,WASM_F32,WASM_F32,
        WASM_F64,WASM_F64,WASM_F64,WASM_F64,WASM_F64,WASM_I32,WASM_I64,WASM_F32,WASM_F64
    };
    if (op>=0xa7 && op<=0xbf) { return (struct wasm_numeric){input[op-0xa7],1,output[op-0xa7]}; }
    return (struct wasm_numeric){0};
}

static uint64_t integer_compare(unsigned op,uint64_t a,uint64_t b,bool narrow)
{
    int64_t x=narrow ? (int32_t)a : (int64_t)a;
    int64_t y=narrow ? (int32_t)b : (int64_t)b;
    switch (op) {
    case 0:return !b;
    case 1:return a==b;
    case 2:return a!=b;
    case 3:return x<y;
    case 4:return a<b;
    case 5:return x>y;
    case 6:return a>b;
    case 7:return x<=y;
    case 8:return a<=b;
    case 9:return x>=y;
    default:return a>=b;
    }
}

static bool integer_arithmetic(unsigned op,uint64_t a,uint64_t b,bool narrow,uint64_t *out)
{
    unsigned width=narrow ? 32 : 64,shift=(unsigned)b&(width-1),other=(0-shift)&(width-1);
    int64_t x=narrow ? (int32_t)a : (int64_t)a;
    int64_t y=narrow ? (int32_t)b : (int64_t)b;
    int64_t min=narrow ? INT32_MIN : INT64_MIN;
    switch (op) {
    case 0:*out=b ? (unsigned)__builtin_clzll(b)-(64-width) : width;break;
    case 1:*out=b ? (unsigned)__builtin_ctzll(b) : width;break;
    case 2:
        *out=0;
        while (b) { ++*out;b&=b-1; }
        break;
    case 3:*out=a+b;break;
    case 4:*out=a-b;break;
    case 5:*out=a*b;break;
    case 6:
        if (!y || (x==min && y==-1)) { return false; }
        *out=(uint64_t)(x/y);break;
    case 7:if (!b) { return false; }*out=a/b;break;
    case 8:if (!y) { return false; }*out=y==-1 ? 0 : (uint64_t)(x%y);break;
    case 9:if (!b) { return false; }*out=a%b;break;
    case 10:*out=a&b;break;
    case 11:*out=a|b;break;
    case 12:*out=a^b;break;
    case 13:*out=a<<shift;break;
    case 14:*out=(uint64_t)(x>>shift);break;
    case 15:*out=a>>shift;break;
    case 16:*out=(a<<shift)|(a>>other);break;
    case 17:*out=(a>>shift)|(a<<other);break;
    default:return false;
    }
    if (narrow) { *out=(uint32_t)*out; }
    return true;
}

union bits32 { uint32_t raw;float number; };
union bits64 { uint64_t raw;double number; };

static uint64_t float_compare(unsigned op,double a,double b)
{
    switch (op) {
    case 0:return a==b;
    case 1:return a!=b;
    case 2:return a<b;
    case 3:return a>b;
    case 4:return a<=b;
    default:return a>=b;
    }
}

/* Use the corresponding scalar precision and the instruction's rounding mode. */
#define F1(MN,S) __asm__(MN " %" S "0, %" S "1" : "=w"(result) : "w"(right))
#define F2(MN,S) __asm__(MN " %" S "0, %" S "1, %" S "2" : "=w"(result) : "w"(left),"w"(right))
#define FLOAT_ARITHMETIC(S) \
    switch (op) { \
    case 0:F1("fabs",S);break; \
    case 1:F1("fneg",S);break; \
    case 2:F1("frintp",S);break; \
    case 3:F1("frintm",S);break; \
    case 4:F1("frintz",S);break; \
    case 5:F1("frintn",S);break; \
    case 6:F1("fsqrt",S);break; \
    case 7:result=left+right;break; \
    case 8:result=left-right;break; \
    case 9:result=left*right;break; \
    case 10:result=left/right;break; \
    case 11:F2("fmin",S);break; \
    case 12:F2("fmax",S);break; \
    default:return (a&~sign)|(b&sign); \
    }

static uint64_t float32_arithmetic(unsigned op,uint32_t a,uint32_t b)
{
    const uint32_t sign=UINT32_C(1)<<31;
    float left=((union bits32){.raw=a}).number,right=((union bits32){.raw=b}).number,result;
    FLOAT_ARITHMETIC("s");
    return ((union bits32){.number=result}).raw;
}

static uint64_t float64_arithmetic(unsigned op,uint64_t a,uint64_t b)
{
    const uint64_t sign=UINT64_C(1)<<63;
    double left=((union bits64){.raw=a}).number,right=((union bits64){.raw=b}).number,result;
    FLOAT_ARITHMETIC("d");
    return ((union bits64){.number=result}).raw;
}

static bool truncate_integer(double number,bool wide,bool sign,uint64_t *out)
{
    double result;
    __asm__("frintz %d0, %d1" : "=w"(result) : "w"(number));
    double bound=wide ? (sign ? 0x1p63 : 0x1p64) : (sign ? 0x1p31 : 0x1p32);
    if (!(result>=(sign ? -bound : 0.0) && result<bound)) { return false; }
    if (sign) { *out=wide ? (uint64_t)(int64_t)result : (uint32_t)(int32_t)result; }
    else { *out=wide ? (uint64_t)result : (uint32_t)result; }
    return true;
}

static bool convert(unsigned op,uint64_t b,uint64_t *out)
{
    switch (op) {
    case 0xa7:*out=(uint32_t)b;break;
    case 0xa8:case 0xa9:case 0xaa:case 0xab:case 0xae:case 0xaf:case 0xb0:case 0xb1: {
        unsigned variant=op>=0xae ? op-0xae : op-0xa8;
        double number=variant<2 ? ((union bits32){.raw=(uint32_t)b}).number : ((union bits64){.raw=b}).number;
        return truncate_integer(number,op>=0xae,!(variant&1),out);
    }
    case 0xac:*out=(uint64_t)(int64_t)(int32_t)b;break;
    case 0xad:*out=(uint32_t)b;break;
    case 0xb2:*out=((union bits32){.number=(float)(int32_t)b}).raw;break;
    case 0xb3:*out=((union bits32){.number=(float)(uint32_t)b}).raw;break;
    case 0xb4:*out=((union bits32){.number=(float)(int64_t)b}).raw;break;
    case 0xb5:*out=((union bits32){.number=(float)b}).raw;break;
    case 0xb6:*out=((union bits32){.number=(float)((union bits64){.raw=b}).number}).raw;break;
    case 0xb7:*out=((union bits64){.number=(double)(int32_t)b}).raw;break;
    case 0xb8:*out=((union bits64){.number=(double)(uint32_t)b}).raw;break;
    case 0xb9:*out=((union bits64){.number=(double)(int64_t)b}).raw;break;
    case 0xba:*out=((union bits64){.number=(double)b}).raw;break;
    case 0xbb:*out=((union bits64){.number=((union bits32){.raw=(uint32_t)b}).number}).raw;break;
    case 0xbc:case 0xbe:*out=(uint32_t)b;break;
    case 0xbd:case 0xbf:*out=b;break;
    default:return false;
    }
    return true;
}

bool wasm_numeric_exec(unsigned op,uint64_t a,uint64_t b,uint64_t *out)
{
    if (op>=0x45 && op<=0x4f) { *out=integer_compare(op-0x45,(uint32_t)a,(uint32_t)b,true); }
    else if (op>=0x50 && op<=0x5a) { *out=integer_compare(op-0x50,a,b,false); }
    else if (op>=0x5b && op<=0x60) {
        *out=float_compare(op-0x5b,((union bits32){.raw=(uint32_t)a}).number,((union bits32){.raw=(uint32_t)b}).number);
    } else if (op>=0x61 && op<=0x66) {
        *out=float_compare(op-0x61,((union bits64){.raw=a}).number,((union bits64){.raw=b}).number);
    } else if (op>=0x67 && op<=0x78) { return integer_arithmetic(op-0x67,(uint32_t)a,(uint32_t)b,true,out); }
    else if (op>=0x79 && op<=0x8a) { return integer_arithmetic(op-0x79,a,b,false,out); }
    else if (op>=0x8b && op<=0x98) { *out=float32_arithmetic(op-0x8b,(uint32_t)a,(uint32_t)b); }
    else if (op>=0x99 && op<=0xa6) { *out=float64_arithmetic(op-0x99,a,b); }
    else { return convert(op,b,out); }
    return true;
}
