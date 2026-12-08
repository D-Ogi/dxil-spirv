RWStructuredBuffer<float2> Out : register(u1);

float4 main(noperspective centroid float2 uv : TEXCOORD0,
            sample float4 pos : SV_Position) : SV_Target
{
	Out[0] = pos.xy + uv;
	return float4(0, 0, 0, 1);
}
