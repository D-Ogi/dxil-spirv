float4 main(float4 pos : SV_Position, uint sample_index : SV_SampleIndex) : SV_Target
{
	return pos + float(sample_index);
}
