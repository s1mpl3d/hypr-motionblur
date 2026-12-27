// Optical flow motion blur for gamescope (--reshade-effect).

#define STRENGTH 1.0
#define HUD_PROTECTION 1

#define TARGET_FPS 60.0
#define MAX_BLUR_PX 128.0
#define MIN_CONTRAST 0.02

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

float4 Tap(sampler s, float2 uv) { return tex2Dlod(s, float4(uv, 0.0, 0.0)); }
float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }

void VS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD)
{
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 FpsPS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    bool valid = frametime > 0.0 && frametime < 250.0;
    float fps = valid ? min(1000.0 / frametime, 1000.0) : 0.0;
    return float4(fps, 0.0, 0.0, valid ? 0.1 : 0.0);
}

float Luma4PS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    return 0.25 * (Luma(Tap(BackBuffer, uv - PX).rgb) + Luma(Tap(BackBuffer, uv + float2(PX.x, -PX.y)).rgb)
                 + Luma(Tap(BackBuffer, uv + float2(-PX.x, PX.y)).rgb) + Luma(Tap(BackBuffer, uv + PX).rgb));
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
    float2 f0 = Tap(Flow4, uv).xy;
    float2 v = f0 * (STRENGTH * Tap(Fps, float2(0.5, 0.5)).r / TARGET_FPS);
    float len = length(v / PX);
    if (len < 1.0)
        return float4(Tap(BackBuffer, uv).rgb, 1.0);
    if (len > MAX_BLUR_PX)
        v *= MAX_BLUR_PX / len;
    float minF = HUD_PROTECTION ? 0.5 * length(f0) : -1.0;
    float3 acc = 0.0;
    float wsum = 0.0;
    for (int i = 0; i < 16; i++)
    {
        float2 t = uv + v * ((float(i) + 0.5) / 16.0 - 0.5);
        float w = step(minF, length(Tap(Flow4, t).xy));
        acc += Tap(BackBuffer, t).rgb * w;
        wsum += w;
    }
    return float4((wsum > 0.0 ? acc / wsum : Tap(BackBuffer, uv).rgb), 1.0);
}

technique MotionBlur
{
    pass { VertexShader = VS; PixelShader = FpsPS; RenderTarget = FpsTex; BlendEnable = true; SrcBlend = SRCALPHA; DestBlend = INVSRCALPHA; }
    pass { VertexShader = VS; PixelShader = Luma4PS; RenderTarget = Cur4Tex; }
    pass { VertexShader = VS; PixelShader = Luma16PS; RenderTarget = Cur16Tex; }
    pass { VertexShader = VS; PixelShader = Flow16PS; RenderTarget = Flow16Tex; }
    pass { VertexShader = VS; PixelShader = Flow4PS; RenderTarget = Flow4Tex; }
    pass { VertexShader = VS; PixelShader = Save4PS; RenderTarget = Prev4Tex; }
    pass { VertexShader = VS; PixelShader = Save16PS; RenderTarget = Prev16Tex; }
    pass { VertexShader = VS; PixelShader = BlurPS; }
}
