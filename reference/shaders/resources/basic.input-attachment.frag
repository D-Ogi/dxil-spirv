#version 460

layout(input_attachment_index = 0, set = 1000, binding = 0) uniform subpassInput _8;
layout(input_attachment_index = 1, set = 1000, binding = 1) uniform isubpassInput _12;
layout(input_attachment_index = 2, set = 1000, binding = 2) uniform usubpassInput _16;
layout(set = 1001, binding = 3) uniform subpassInput _17;
layout(set = 1001, binding = 4) uniform usubpassInput _18;
layout(input_attachment_index = 5, set = 1000, binding = 5) uniform subpassInputMS _21;
layout(set = 1001, binding = 6) uniform subpassInputMS _22;

layout(location = 0) out vec4 SV_Target;

void main()
{
    vec4 _53 = subpassLoad(_8);
    uvec4 _63 = uvec4(subpassLoad(_12));
    uvec4 _72 = subpassLoad(_16);
    vec4 _86 = subpassLoad(_21, uint(gl_SampleID));
    float _94 = subpassLoad(_22, uint(gl_SampleID)).x + (float(subpassLoad(_18).x) + subpassLoad(_17).x);
    SV_Target.x = (((_94 + _53.x) + float(int(_63.x))) + float(_72.x)) + _86.x;
    SV_Target.y = (((_94 + _53.y) + float(int(_63.y))) + float(_72.y)) + _86.y;
    SV_Target.z = (((_94 + _53.z) + float(int(_63.z))) + float(_72.z)) + _86.z;
    SV_Target.w = (((_94 + _53.w) + float(int(_63.w))) + float(_72.w)) + _86.w;
}


#if 0
// SPIR-V disassembly
; SPIR-V
; Version: 1.6
; Generator: Unknown(30017); 21022
; Bound: 119
; Schema: 0
OpCapability Shader
OpCapability StorageImageMultisample
OpCapability SampleRateShading
OpCapability InputAttachment
OpCapability VulkanMemoryModel
%41 = OpExtInstImport "GLSL.std.450"
OpMemoryModel Logical Vulkan
OpEntryPoint Fragment %3 "main" %8 %12 %16 %17 %18 %21 %22 %25 %27 %29
OpExecutionMode %3 OriginUpperLeft
OpName %3 "main"
OpName %25 "SV_Position"
OpName %27 "SV_SampleIndex"
OpName %29 "SV_Target"
OpDecorate %8 DescriptorSet 1000
OpDecorate %8 Binding 0
OpDecorate %8 InputAttachmentIndex 0
OpDecorate %12 DescriptorSet 1000
OpDecorate %12 Binding 1
OpDecorate %12 InputAttachmentIndex 1
OpDecorate %16 DescriptorSet 1000
OpDecorate %16 Binding 2
OpDecorate %16 InputAttachmentIndex 2
OpDecorate %17 DescriptorSet 1001
OpDecorate %17 Binding 3
OpDecorate %18 DescriptorSet 1001
OpDecorate %18 Binding 4
OpDecorate %21 DescriptorSet 1000
OpDecorate %21 Binding 5
OpDecorate %21 InputAttachmentIndex 5
OpDecorate %22 DescriptorSet 1001
OpDecorate %22 Binding 6
OpDecorate %25 BuiltIn FragCoord
OpDecorate %27 BuiltIn SampleId
OpDecorate %27 Flat
OpDecorate %29 Location 0
%1 = OpTypeVoid
%2 = OpTypeFunction %1
%5 = OpTypeFloat 32
%6 = OpTypeImage %5 SubpassData 0 0 0 2 Unknown
%7 = OpTypePointer UniformConstant %6
%8 = OpVariable %7 UniformConstant
%9 = OpTypeInt 32 1
%10 = OpTypeImage %9 SubpassData 0 0 0 2 Unknown
%11 = OpTypePointer UniformConstant %10
%12 = OpVariable %11 UniformConstant
%13 = OpTypeInt 32 0
%14 = OpTypeImage %13 SubpassData 0 0 0 2 Unknown
%15 = OpTypePointer UniformConstant %14
%16 = OpVariable %15 UniformConstant
%17 = OpVariable %7 UniformConstant
%18 = OpVariable %15 UniformConstant
%19 = OpTypeImage %5 SubpassData 0 0 1 2 Unknown
%20 = OpTypePointer UniformConstant %19
%21 = OpVariable %20 UniformConstant
%22 = OpVariable %20 UniformConstant
%23 = OpTypeVector %5 4
%24 = OpTypePointer Input %23
%25 = OpVariable %24 Input
%26 = OpTypePointer Input %13
%27 = OpVariable %26 Input
%28 = OpTypePointer Output %23
%29 = OpVariable %28 Output
%37 = OpTypePointer Input %5
%39 = OpConstant %13 0
%44 = OpConstant %5 0.5
%46 = OpConstant %13 1
%54 = OpTypeVector %13 2
%55 = OpConstantComposite %54 %39 %39
%60 = OpTypeVector %9 4
%62 = OpTypeVector %13 4
%111 = OpTypePointer Output %5
%115 = OpConstant %13 2
%117 = OpConstant %13 3
%3 = OpFunction %1 None %2
%4 = OpLabel
OpBranch %118
%118 = OpLabel
%30 = OpLoad %19 %22
%31 = OpLoad %19 %21
%32 = OpLoad %14 %18
%33 = OpLoad %6 %17
%34 = OpLoad %14 %16
%35 = OpLoad %10 %12
%36 = OpLoad %6 %8
%38 = OpAccessChain %37 %25 %39
%40 = OpLoad %5 %38
%42 = OpExtInst %5 %41 Floor %40
%43 = OpFAdd %5 %42 %44
%45 = OpAccessChain %37 %25 %46
%47 = OpLoad %5 %45
%48 = OpExtInst %5 %41 Floor %47
%49 = OpFAdd %5 %48 %44
%50 = OpLoad %13 %27
%51 = OpConvertFToS %13 %43
%52 = OpConvertFToS %13 %49
%53 = OpImageRead %23 %36 %55 None
%56 = OpCompositeExtract %5 %53 0
%57 = OpCompositeExtract %5 %53 1
%58 = OpCompositeExtract %5 %53 2
%59 = OpCompositeExtract %5 %53 3
%61 = OpImageRead %60 %35 %55 None
%63 = OpBitcast %62 %61
%64 = OpCompositeExtract %13 %63 0
%65 = OpCompositeExtract %13 %63 1
%66 = OpCompositeExtract %13 %63 2
%67 = OpCompositeExtract %13 %63 3
%68 = OpConvertSToF %5 %64
%69 = OpConvertSToF %5 %65
%70 = OpConvertSToF %5 %66
%71 = OpConvertSToF %5 %67
%72 = OpImageRead %62 %34 %55 None
%73 = OpCompositeExtract %13 %72 0
%74 = OpCompositeExtract %13 %72 1
%75 = OpCompositeExtract %13 %72 2
%76 = OpCompositeExtract %13 %72 3
%77 = OpConvertUToF %5 %73
%78 = OpConvertUToF %5 %74
%79 = OpConvertUToF %5 %75
%80 = OpConvertUToF %5 %76
%81 = OpImageRead %23 %33 %55 None
%82 = OpCompositeExtract %5 %81 0
%83 = OpImageRead %62 %32 %55 None
%84 = OpCompositeExtract %13 %83 0
%85 = OpConvertUToF %5 %84
%86 = OpImageRead %23 %31 %55 Sample %50
%87 = OpCompositeExtract %5 %86 0
%88 = OpCompositeExtract %5 %86 1
%89 = OpCompositeExtract %5 %86 2
%90 = OpCompositeExtract %5 %86 3
%91 = OpImageRead %23 %30 %55 Sample %50
%92 = OpCompositeExtract %5 %91 0
%93 = OpFAdd %5 %85 %82
%94 = OpFAdd %5 %92 %93
%95 = OpFAdd %5 %94 %56
%96 = OpFAdd %5 %95 %68
%97 = OpFAdd %5 %96 %77
%98 = OpFAdd %5 %97 %87
%99 = OpFAdd %5 %94 %57
%100 = OpFAdd %5 %99 %69
%101 = OpFAdd %5 %100 %78
%102 = OpFAdd %5 %101 %88
%103 = OpFAdd %5 %94 %58
%104 = OpFAdd %5 %103 %70
%105 = OpFAdd %5 %104 %79
%106 = OpFAdd %5 %105 %89
%107 = OpFAdd %5 %94 %59
%108 = OpFAdd %5 %107 %71
%109 = OpFAdd %5 %108 %80
%110 = OpFAdd %5 %109 %90
%112 = OpAccessChain %111 %29 %39
OpStore %112 %98
%113 = OpAccessChain %111 %29 %46
OpStore %113 %102
%114 = OpAccessChain %111 %29 %115
OpStore %114 %106
%116 = OpAccessChain %111 %29 %117
OpStore %116 %110
OpReturn
OpFunctionEnd
#endif
