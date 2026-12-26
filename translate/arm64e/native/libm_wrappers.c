extern void sincosf(float x, float *sinp, float *cosp);
extern double exp10(double x);

struct switch_float2 {
    float s;
    float c;
};

struct switch_float2 switch_sincosf_stret(float x)
{
    struct switch_float2 r;
    sincosf(x, &r.s, &r.c);
    return r;
}

double switch_exp10(double x)
{
    return exp10(x);
}
