// Optical flow motion blur + CAS, vibrance, contrast and bloom for gamescope (--reshade-effect).

#define STRENGTH 1.0
#define HUD_PROTECTION 1
#define POST_PROCESSING 0

#define TARGET_FPS 60.0
#define MAX_BLUR_PX 128.0
#define MIN_CONTRAST 0.02
#define SHARPNESS 0.5
#define VIBRANCE 0.2
#define CONTRAST 0.15
#define BLOOM_THRESHOLD 0.7
#define BLOOM_INTENSITY 0.3

#define W4 (BUFFER_WIDTH / 4)
#define H4 (BUFFER_HEIGHT / 4)
#define W16 (BUFFER_WIDTH / 16)
#define H16 (BUFFER_HEIGHT / 16)
#define PX float2(BUFFER_RCP_WIDTH, BUFFER_RCP_HEIGHT)

uniform float frametime < source = "frametime"; >;

texture BackBufferTex : COLOR;
texture Cur4Tex { Width = W4; Height = H4; Format = R16F; };
texture Prev4Tex { Width = W4; Height = H4; Format = R16F; };
texture Cur16Tex { Width = W16; Height = H16; Format = R16F; };
texture Prev16Tex { Width = W16; Height = H16; Format = R16F; };
texture Flow16Tex { Width = W16; Height = H16; Format = RGBA16F; };
texture Flow4Tex { Width = W4; Height = H4; Format = RGBA16F; };
texture FpsTex { Width = 1; Height = 1; Format = R16F; };

sampler BackBuffer { Texture = BackBufferTex; };
sampler Cur4 { Texture = Cur4Tex; };
sampler Prev4 { Texture = Prev4Tex; };
sampler Cur16 { Texture = Cur16Tex; };
sampler Prev16 { Texture = Prev16Tex; };
sampler Flow16 { Texture = Flow16Tex; MinFilter = POINT; MagFilter = POINT; };
sampler Flow4 { Texture = Flow4Tex; };
sampler Fps { Texture = FpsTex; };

#if POST_PROCESSING
texture GradeTex { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA8; };
texture BloomATex { Width = W4; Height = H4; Format = RGBA16F; };
texture BloomBTex { Width = W4; Height = H4; Format = RGBA16F; };
sampler Color { Texture = GradeTex; };
sampler BloomA { Texture = BloomATex; };
sampler BloomB { Texture = BloomBTex; };
#else
#define Color BackBuffer
#endif

float4 Tap(sampler s, float2 uv) { return tex2Dlod(s, float4(uv, 0.0, 0.0)); }
float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }

void VS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD)
{
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

#if POST_PROCESSING
float3 P(float2 uv, float x, float y) { return Tap(BackBuffer, uv + float2(x, y) * PX).rgb; }

float4 GradePS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float3 b = P(uv, 0.0, -1.0), d = P(uv, -1.0, 0.0), e = P(uv, 0.0, 0.0), f = P(uv, 1.0, 0.0), h = P(uv, 0.0, 1.0);
    float3 mn = min(min(min(b, d), min(f, h)), e), mx = max(max(max(b, d), max(f, h)), e);
    float3 amp = sqrt(saturate(min(mn, 2.0 - mx) / max(mx, 1e-5)));
    float3 w = amp * (-1.0 / lerp(8.0, 5.0, SHARPNESS));
    float3 c = saturate((b * w + d * w + f * w + h * w + e) / (1.0 + 4.0 * w));
    float l = Luma(c), sat = max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b));
    c = saturate(lerp(float3(l, l, l), c, 1.0 + VIBRANCE * (1.0 - sign(VIBRANCE) * sat)));
    return float4(lerp(c, c * c * (3.0 - 2.0 * c), CONTRAST), 1.0);
}

float4 BrightPS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float3 c = 0.25 * (Tap(Color, uv - PX).rgb + Tap(Color, uv + float2(PX.x, -PX.y)).rgb
                     + Tap(Color, uv + float2(-PX.x, PX.y)).rgb + Tap(Color, uv + PX).rgb);
    float l = Luma(c);
    return float4(c * max(l - BLOOM_THRESHOLD, 0.0) / max(l, 1e-4), 1.0);
}

float3 Gauss(sampler s, float2 uv, float2 dir)
{
    float3 acc = Tap(s, uv).rgb * 0.2270270;
    float wt[4] = { 0.1945946, 0.1216216, 0.0540541, 0.0162162 };
    for (int i = 0; i < 4; i++)
        acc += (Tap(s, uv + dir * float(i + 1)).rgb + Tap(s, uv - dir * float(i + 1)).rgb) * wt[i];
    return acc;
}

float4 GaussHPS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target { return float4(Gauss(BloomA, uv, float2(1.5 / W4, 0.0)), 1.0); }
float4 GaussVPS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target { return float4(Gauss(BloomB, uv, float2(0.0, 1.5 / H4)), 1.0); }
#endif

float4 FpsPS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    bool valid = frametime > 0.0 && frametime < 250.0;
    float fps = valid ? min(1000.0 / frametime, 1000.0) : 0.0;
    return float4(fps, 0.0, 0.0, valid ? 0.1 : 0.0);
}

float Luma4PS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    return 0.25 * (Luma(Tap(Color, uv - PX).rgb) + Luma(Tap(Color, uv + float2(PX.x, -PX.y)).rgb)
                 + Luma(Tap(Color, uv + float2(-PX.x, PX.y)).rgb) + Luma(Tap(Color, uv + PX).rgb));
}

float Luma16PS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float2 d = PX * 4.0;
    return 0.25 * (Tap(Cur4, uv - d).r + Tap(Cur4, uv + float2(d.x, -d.y)).r
                 + Tap(Cur4, uv + float2(-d.x, d.y)).r + Tap(Cur4, uv + d).r);
}

float Cost(sampler cur, sampler prev, float2 uv, float2 d, float2 ts)
{
    float s = 0.0;
    for (int i = 0; i < 9; i++)
    {
        float2 p = uv + float2(i % 3 - 1, i / 3 - 1) * ts;
        s += abs(Tap(cur, p).r - Tap(prev, p + d).r);
    }
    return s;
}

float Range(sampler cur, float2 uv, float2 ts)
{
    float lo = 1.0, hi = 0.0;
    for (int i = 0; i < 9; i++)
    {
        float v = Tap(cur, uv + float2(i % 3 - 1, i / 3 - 1) * ts).r;
        lo = min(lo, v);
        hi = max(hi, v);
    }
    return hi - lo;
}

float4 Flow16PS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float2 ts = PX * 16.0;
    float2 bd = 0.0;
    if (Range(Cur16, uv, ts) >= MIN_CONTRAST)
    {
        float best = 1e9;
        for (int y = -4; y <= 4; y++)
        for (int x = -4; x <= 4; x++)
        {
            float2 d = float2(x, y) * ts;
            float k = Cost(Cur16, Prev16, uv, d, ts) + 0.004 * length(float2(x, y));
            if (k < best) { best = k; bd = d; }
        }
    }
    return float4(bd, 0.0, 0.0);
}

float4 Flow4PS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float2 ts = PX * 4.0;
    if (Range(Cur4, uv, ts) < MIN_CONTRAST)
        return float4(0.0, 0.0, 0.0, 0.0);
    float2 d0 = Tap(Flow16, uv).xy;
    float best = Cost(Cur4, Prev4, uv, float2(0.0, 0.0), ts);
    float2 bd = 0.0;
    for (int y = -2; y <= 2; y++)
    for (int x = -2; x <= 2; x++)
    {
        float2 d = d0 + float2(x, y) * ts;
        float k = Cost(Cur4, Prev4, uv, d, ts);
        if (k < best) { best = k; bd = d; }
    }
    float cxm = Cost(Cur4, Prev4, uv, bd - float2(ts.x, 0.0), ts), cxp = Cost(Cur4, Prev4, uv, bd + float2(ts.x, 0.0), ts);
    float cym = Cost(Cur4, Prev4, uv, bd - float2(0.0, ts.y), ts), cyp = Cost(Cur4, Prev4, uv, bd + float2(0.0, ts.y), ts);
    float dx = cxm - 2.0 * best + cxp, dy = cym - 2.0 * best + cyp;
    float2 sub = float2(dx > 1e-5 ? 0.5 * (cxm - cxp) / dx : 0.0, dy > 1e-5 ? 0.5 * (cym - cyp) / dy : 0.0);
    return float4(bd + clamp(sub, -0.5, 0.5) * ts, 0.0, 0.0);
}

float Save4PS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target { return Tap(Cur4, uv).r; }
float Save16PS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target { return Tap(Cur16, uv).r; }

float4 BlurPS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
#if POST_PROCESSING
    float3 glow = Tap(BloomA, uv).rgb * BLOOM_INTENSITY;
#else
    float3 glow = 0.0;
#endif
    float2 f0 = Tap(Flow4, uv).xy;
    float2 v = f0 * (STRENGTH * Tap(Fps, float2(0.5, 0.5)).r / TARGET_FPS);
    float len = length(v / PX);
    if (len < 1.0)
        return float4(Tap(Color, uv).rgb + glow, 1.0);
    if (len > MAX_BLUR_PX)
        v *= MAX_BLUR_PX / len;
    float minF = HUD_PROTECTION ? 0.5 * length(f0) : -1.0;
    float3 acc = 0.0;
    float wsum = 0.0;
    for (int i = 0; i < 16; i++)
    {
        float2 t = uv + v * ((float(i) + 0.5) / 16.0 - 0.5);
        float w = step(minF, length(Tap(Flow4, t).xy));
        acc += Tap(Color, t).rgb * w;
        wsum += w;
    }
    return float4((wsum > 0.0 ? acc / wsum : Tap(Color, uv).rgb) + glow, 1.0);
}

technique MotionBlur
{
#if POST_PROCESSING
    pass { VertexShader = VS; PixelShader = GradePS; RenderTarget = GradeTex; }
    pass { VertexShader = VS; PixelShader = BrightPS; RenderTarget = BloomATex; }
    pass { VertexShader = VS; PixelShader = GaussHPS; RenderTarget = BloomBTex; }
    pass { VertexShader = VS; PixelShader = GaussVPS; RenderTarget = BloomATex; }
    pass { VertexShader = VS; PixelShader = GaussHPS; RenderTarget = BloomBTex; }
    pass { VertexShader = VS; PixelShader = GaussVPS; RenderTarget = BloomATex; }
#endif
    pass { VertexShader = VS; PixelShader = FpsPS; RenderTarget = FpsTex; BlendEnable = true; SrcBlend = SRCALPHA; DestBlend = INVSRCALPHA; }
    pass { VertexShader = VS; PixelShader = Luma4PS; RenderTarget = Cur4Tex; }
    pass { VertexShader = VS; PixelShader = Luma16PS; RenderTarget = Cur16Tex; }
    pass { VertexShader = VS; PixelShader = Flow16PS; RenderTarget = Flow16Tex; }
    pass { VertexShader = VS; PixelShader = Flow4PS; RenderTarget = Flow4Tex; }
    pass { VertexShader = VS; PixelShader = Save4PS; RenderTarget = Prev4Tex; }
    pass { VertexShader = VS; PixelShader = Save16PS; RenderTarget = Prev16Tex; }
    pass { VertexShader = VS; PixelShader = BlurPS; }
}
