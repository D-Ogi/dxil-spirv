RWStructuredBuffer<uint> Out : register(u1);

float4 main(float4 pos : SV_Position, uint si : SV_SampleIndex) : SV_Target
{
	uint2 p = (uint2)(pos.xy - float2(0.5, 0.5));
	Out[p.x * 4 + si] = p.y;
	return float4(0, 0, 0, 1);
}
