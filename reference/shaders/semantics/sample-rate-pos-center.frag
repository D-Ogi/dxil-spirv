#version 460

layout(location = 0) out vec4 SV_Target;

void main()
{
    float _36 = float(uint(gl_SampleID));
    SV_Target.x = _36 + (floor(gl_FragCoord.x) + 0.5);
    SV_Target.y = _36 + (floor(gl_FragCoord.y) + 0.5);
    SV_Target.z = _36 + gl_FragCoord.z;
    SV_Target.w = _36 + (1.0 / gl_FragCoord.w);
}


#if 0
// SPIR-V disassembly
; SPIR-V
; Version: 1.6
; Generator: Unknown(30017); 21022
; Bound: 47
; Schema: 0
OpCapability Shader
OpCapability SampleRateShading
OpCapability VulkanMemoryModel
%18 = OpExtInstImport "GLSL.std.450"
OpMemoryModel Logical Vulkan
OpEntryPoint Fragment %3 "main" %8 %11 %13
OpExecutionMode %3 OriginUpperLeft
OpName %3 "main"
OpName %8 "SV_Position"
OpName %11 "SV_SampleIndex"
OpName %13 "SV_Target"
OpDecorate %8 BuiltIn FragCoord
OpDecorate %11 BuiltIn SampleId
OpDecorate %11 Flat
OpDecorate %13 Location 0
%1 = OpTypeVoid
%2 = OpTypeFunction %1
%5 = OpTypeFloat 32
%6 = OpTypeVector %5 4
%7 = OpTypePointer Input %6
%8 = OpVariable %7 Input
%9 = OpTypeInt 32 0
%10 = OpTypePointer Input %9
%11 = OpVariable %10 Input
%12 = OpTypePointer Output %6
%13 = OpVariable %12 Output
%14 = OpTypePointer Input %5
%16 = OpConstant %9 0
%21 = OpConstant %5 0.5
%23 = OpConstant %9 1
%28 = OpConstant %9 2
%31 = OpConstant %9 3
%34 = OpConstant %5 1
%41 = OpTypePointer Output %5
%3 = OpFunction %1 None %2
%4 = OpLabel
OpBranch %46
%46 = OpLabel
%15 = OpAccessChain %14 %8 %16
%17 = OpLoad %5 %15
%19 = OpExtInst %5 %18 Floor %17
%20 = OpFAdd %5 %19 %21
%22 = OpAccessChain %14 %8 %23
%24 = OpLoad %5 %22
%25 = OpExtInst %5 %18 Floor %24
%26 = OpFAdd %5 %25 %21
%27 = OpAccessChain %14 %8 %28
%29 = OpLoad %5 %27
%30 = OpAccessChain %14 %8 %31
%32 = OpLoad %5 %30
%33 = OpFDiv %5 %34 %32
%35 = OpLoad %9 %11
%36 = OpConvertUToF %5 %35
%37 = OpFAdd %5 %36 %20
%38 = OpFAdd %5 %36 %26
%39 = OpFAdd %5 %36 %29
%40 = OpFAdd %5 %36 %33
%42 = OpAccessChain %41 %13 %16
OpStore %42 %37
%43 = OpAccessChain %41 %13 %23
OpStore %43 %38
%44 = OpAccessChain %41 %13 %28
OpStore %44 %39
%45 = OpAccessChain %41 %13 %31
OpStore %45 %40
OpReturn
OpFunctionEnd
#endif
