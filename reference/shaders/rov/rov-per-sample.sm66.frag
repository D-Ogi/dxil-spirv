#version 460
#extension GL_EXT_nonuniform_qualifier : require
#ifdef GL_ARB_fragment_shader_interlock
#extension GL_ARB_fragment_shader_interlock : enable
#define SPIRV_Cross_beginInvocationInterlock() beginInvocationInterlockARB()
#define SPIRV_Cross_endInvocationInterlock() endInvocationInterlockARB()
#elif defined(GL_INTEL_fragment_shader_ordering)
#extension GL_INTEL_fragment_shader_ordering : enable
#define SPIRV_Cross_beginInvocationInterlock() beginFragmentShaderOrderingINTEL()
#define SPIRV_Cross_endInvocationInterlock()
#endif
#if defined(GL_ARB_fragment_shader_interlock)
layout(sample_interlock_ordered) in;
#elif !defined(GL_INTEL_fragment_shader_ordering)
#error Fragment Shader Interlock/Ordering extension missing!
#endif
layout(early_fragment_tests) in;

layout(set = 0, binding = 0, r32ui) uniform uimageBuffer _9[];
layout(set = 0, binding = 0, r32ui) uniform uimageBuffer _12[];
layout(set = 0, binding = 0, r32f) uniform imageBuffer _17[];
layout(set = 0, binding = 0, r32f) uniform image1D _21[];
layout(set = 0, binding = 0, r32f) uniform image2D _25[];

uint ByteAddressMask(uint index, uint stride)
{
    return index & (4294967295u / stride);
}

void main()
{
    uint _47 = uint(gl_SampleID) + uint(floor(gl_FragCoord.x) + 0.5);
    uint _48 = uint(floor(gl_FragCoord.y) + 0.5) + uint(gl_SampleID);
    uint _54 = (_48 * 1000u) + _47;
    uint _66 = ByteAddressMask(_54 * 4u, 4u);
    SPIRV_Cross_beginInvocationInterlock();
    uvec4 _68 = imageLoad(_9[0u], int(_66));
    uvec4 _71 = imageLoad(_9[0u], int(_66 + 1u));
    uvec4 _74 = imageLoad(_9[0u], int(_66 + 2u));
    uvec4 _78 = imageLoad(_9[0u], int(_66 + 3u));
    uvec4 _82 = uvec4(_68.x, _71.x, _74.x, _78.x);
    uint _92 = ByteAddressMask(_54 * 4u, 4u);
    imageStore(_9[0u], int(_92), uvec4(_82.x + 1u));
    imageStore(_9[0u], int(_92 + 1u), uvec4(_82.y + 2u));
    imageStore(_9[0u], int(_92 + 2u), uvec4(_82.z + 3u));
    imageStore(_9[0u], int(_92 + 3u), uvec4(_82.w + 4u));
    uint _102 = _54 * 4u;
    uvec4 _103 = imageLoad(_12[1u], int(_102));
    uvec4 _105 = imageLoad(_12[1u], int(_102 + 1u));
    uvec4 _108 = imageLoad(_12[1u], int(_102 + 2u));
    uvec4 _111 = imageLoad(_12[1u], int(_102 + 3u));
    vec4 _115 = uintBitsToFloat(uvec4(_103.x, _105.x, _108.x, _111.x));
    uint _128 = _54 * 4u;
    imageStore(_12[1u], int(_128), uvec4(floatBitsToUint(_115.x + 1.0)));
    imageStore(_12[1u], int(_128 + 1u), uvec4(floatBitsToUint(_115.y + 2.0)));
    imageStore(_12[1u], int(_128 + 2u), uvec4(floatBitsToUint(_115.z + 3.0)));
    imageStore(_12[1u], int(_128 + 3u), uvec4(floatBitsToUint(_115.w + 4.0)));
    vec4 _143 = imageLoad(_17[2u], int(_54));
    imageStore(_17[2u], int(_54), vec4(_143.x + 1.0, _143.y + 2.0, _143.z + 3.0, _143.w + 4.0));
    vec4 _156 = imageLoad(_21[3u], int(_54));
    imageStore(_21[3u], int(_54), vec4(_156.x + 1.0, _156.y + 2.0, _156.z + 3.0, _156.w + 4.0));
    vec4 _169 = imageLoad(_25[4u], ivec2(uvec2(_47, _48)));
    imageStore(_25[4u], ivec2(uvec2(_47, _48)), vec4(_169.x + 1.0, _169.y + 2.0, _169.z + 3.0, _169.w + 4.0));
    SPIRV_Cross_endInvocationInterlock();
}


#if 0
// SPIR-V disassembly
; SPIR-V
; Version: 1.6
; Generator: Unknown(30017); 21022
; Bound: 183
; Schema: 0
OpCapability Shader
OpCapability SampleRateShading
OpCapability Image1D
OpCapability ImageBuffer
OpCapability StorageImageWriteWithoutFormat
OpCapability RuntimeDescriptorArray
OpCapability VulkanMemoryModel
OpCapability FragmentShaderSampleInterlockEXT
OpExtension "SPV_EXT_descriptor_indexing"
OpExtension "SPV_EXT_fragment_shader_interlock"
%35 = OpExtInstImport "GLSL.std.450"
OpMemoryModel Logical Vulkan
OpEntryPoint Fragment %3 "main" %9 %12 %17 %21 %25 %28 %30
OpExecutionMode %3 OriginUpperLeft
OpExecutionMode %3 EarlyFragmentTests
OpExecutionMode %3 SampleInterlockOrderedEXT
OpName %3 "main"
OpName %28 "SV_Position"
OpName %30 "SV_SampleIndex"
OpName %61 "ByteAddressMask"
OpName %59 "index"
OpName %60 "stride"
OpDecorate %9 DescriptorSet 0
OpDecorate %9 Binding 0
OpDecorate %12 DescriptorSet 0
OpDecorate %12 Binding 0
OpDecorate %17 DescriptorSet 0
OpDecorate %17 Binding 0
OpDecorate %21 DescriptorSet 0
OpDecorate %21 Binding 0
OpDecorate %25 DescriptorSet 0
OpDecorate %25 Binding 0
OpDecorate %28 BuiltIn FragCoord
OpDecorate %30 BuiltIn SampleId
OpDecorate %30 Flat
%1 = OpTypeVoid
%2 = OpTypeFunction %1
%5 = OpTypeInt 32 0
%6 = OpTypeImage %5 Buffer 0 0 0 2 R32ui
%7 = OpTypeRuntimeArray %6
%8 = OpTypePointer UniformConstant %7
%9 = OpVariable %8 UniformConstant
%10 = OpTypeRuntimeArray %6
%11 = OpTypePointer UniformConstant %10
%12 = OpVariable %11 UniformConstant
%13 = OpTypeFloat 32
%14 = OpTypeImage %13 Buffer 0 0 0 2 R32f
%15 = OpTypeRuntimeArray %14
%16 = OpTypePointer UniformConstant %15
%17 = OpVariable %16 UniformConstant
%18 = OpTypeImage %13 1D 0 0 0 2 R32f
%19 = OpTypeRuntimeArray %18
%20 = OpTypePointer UniformConstant %19
%21 = OpVariable %20 UniformConstant
%22 = OpTypeImage %13 2D 0 0 0 2 R32f
%23 = OpTypeRuntimeArray %22
%24 = OpTypePointer UniformConstant %23
%25 = OpVariable %24 UniformConstant
%26 = OpTypeVector %13 4
%27 = OpTypePointer Input %26
%28 = OpVariable %27 Input
%29 = OpTypePointer Input %5
%30 = OpVariable %29 Input
%31 = OpTypePointer Input %13
%33 = OpConstant %5 0
%38 = OpConstant %13 0.5
%40 = OpConstant %5 1
%49 = OpTypePointer UniformConstant %6
%53 = OpConstant %5 1000
%56 = OpConstant %5 4
%58 = OpTypeFunction %5 %5 %5
%64 = OpConstant %5 4294967295
%67 = OpTypeVector %5 4
%69 = OpConstant %5 5
%76 = OpConstant %5 2
%80 = OpConstant %5 3
%121 = OpConstant %13 1
%123 = OpConstant %13 2
%125 = OpConstant %13 3
%127 = OpConstant %13 4
%140 = OpTypePointer UniformConstant %14
%153 = OpTypePointer UniformConstant %18
%166 = OpTypePointer UniformConstant %22
%170 = OpTypeVector %5 2
%3 = OpFunction %1 None %2
%4 = OpLabel
OpBranch %182
%182 = OpLabel
%32 = OpAccessChain %31 %28 %33
%34 = OpLoad %13 %32
%36 = OpExtInst %13 %35 Floor %34
%37 = OpFAdd %13 %36 %38
%39 = OpAccessChain %31 %28 %40
%41 = OpLoad %13 %39
%42 = OpExtInst %13 %35 Floor %41
%43 = OpFAdd %13 %42 %38
%44 = OpLoad %5 %30
%45 = OpConvertFToU %5 %37
%46 = OpConvertFToU %5 %43
%47 = OpIAdd %5 %44 %45
%48 = OpIAdd %5 %46 %44
%50 = OpAccessChain %49 %9 %33
%51 = OpLoad %6 %50
%52 = OpIMul %5 %48 %53
%54 = OpIAdd %5 %52 %47
%55 = OpShiftLeftLogical %5 %54 %56
%57 = OpIMul %5 %54 %56
%66 = OpFunctionCall %5 %61 %57 %56
OpBeginInvocationInterlockEXT
%68 = OpImageRead %67 %51 %66 MakeTexelVisible|NonPrivateTexel %69
%70 = OpCompositeExtract %5 %68 0
%72 = OpIAdd %5 %66 %40
%71 = OpImageRead %67 %51 %72 MakeTexelVisible|NonPrivateTexel %69
%73 = OpCompositeExtract %5 %71 0
%75 = OpIAdd %5 %66 %76
%74 = OpImageRead %67 %51 %75 MakeTexelVisible|NonPrivateTexel %69
%77 = OpCompositeExtract %5 %74 0
%79 = OpIAdd %5 %66 %80
%78 = OpImageRead %67 %51 %79 MakeTexelVisible|NonPrivateTexel %69
%81 = OpCompositeExtract %5 %78 0
%82 = OpCompositeConstruct %67 %70 %73 %77 %81
%83 = OpCompositeExtract %5 %82 0
%84 = OpCompositeExtract %5 %82 1
%85 = OpCompositeExtract %5 %82 2
%86 = OpCompositeExtract %5 %82 3
%87 = OpIAdd %5 %83 %40
%88 = OpIAdd %5 %84 %76
%89 = OpIAdd %5 %85 %80
%90 = OpIAdd %5 %86 %56
%91 = OpIMul %5 %54 %56
%92 = OpFunctionCall %5 %61 %91 %56
%93 = OpCompositeConstruct %67 %87 %87 %87 %87
OpImageWrite %51 %92 %93 MakeTexelAvailable|NonPrivateTexel %69
%94 = OpCompositeConstruct %67 %88 %88 %88 %88
%95 = OpIAdd %5 %92 %40
OpImageWrite %51 %95 %94 MakeTexelAvailable|NonPrivateTexel %69
%96 = OpCompositeConstruct %67 %89 %89 %89 %89
%97 = OpIAdd %5 %92 %76
OpImageWrite %51 %97 %96 MakeTexelAvailable|NonPrivateTexel %69
%98 = OpCompositeConstruct %67 %90 %90 %90 %90
%99 = OpIAdd %5 %92 %80
OpImageWrite %51 %99 %98 MakeTexelAvailable|NonPrivateTexel %69
%100 = OpAccessChain %49 %12 %40
%101 = OpLoad %6 %100
%102 = OpIMul %5 %54 %56
%103 = OpImageRead %67 %101 %102 MakeTexelVisible|NonPrivateTexel %69
%104 = OpCompositeExtract %5 %103 0
%106 = OpIAdd %5 %102 %40
%105 = OpImageRead %67 %101 %106 MakeTexelVisible|NonPrivateTexel %69
%107 = OpCompositeExtract %5 %105 0
%109 = OpIAdd %5 %102 %76
%108 = OpImageRead %67 %101 %109 MakeTexelVisible|NonPrivateTexel %69
%110 = OpCompositeExtract %5 %108 0
%112 = OpIAdd %5 %102 %80
%111 = OpImageRead %67 %101 %112 MakeTexelVisible|NonPrivateTexel %69
%113 = OpCompositeExtract %5 %111 0
%114 = OpCompositeConstruct %67 %104 %107 %110 %113
%115 = OpBitcast %26 %114
%116 = OpCompositeExtract %13 %115 0
%117 = OpCompositeExtract %13 %115 1
%118 = OpCompositeExtract %13 %115 2
%119 = OpCompositeExtract %13 %115 3
%120 = OpFAdd %13 %116 %121
%122 = OpFAdd %13 %117 %123
%124 = OpFAdd %13 %118 %125
%126 = OpFAdd %13 %119 %127
%128 = OpIMul %5 %54 %56
%129 = OpBitcast %5 %120
%130 = OpBitcast %5 %122
%131 = OpBitcast %5 %124
%132 = OpBitcast %5 %126
%133 = OpCompositeConstruct %67 %129 %129 %129 %129
OpImageWrite %101 %128 %133 MakeTexelAvailable|NonPrivateTexel %69
%134 = OpCompositeConstruct %67 %130 %130 %130 %130
%135 = OpIAdd %5 %128 %40
OpImageWrite %101 %135 %134 MakeTexelAvailable|NonPrivateTexel %69
%136 = OpCompositeConstruct %67 %131 %131 %131 %131
%137 = OpIAdd %5 %128 %76
OpImageWrite %101 %137 %136 MakeTexelAvailable|NonPrivateTexel %69
%138 = OpCompositeConstruct %67 %132 %132 %132 %132
%139 = OpIAdd %5 %128 %80
OpImageWrite %101 %139 %138 MakeTexelAvailable|NonPrivateTexel %69
%141 = OpAccessChain %140 %17 %76
%142 = OpLoad %14 %141
%143 = OpImageRead %26 %142 %54 MakeTexelVisible|NonPrivateTexel %69
%144 = OpCompositeExtract %13 %143 0
%145 = OpCompositeExtract %13 %143 1
%146 = OpCompositeExtract %13 %143 2
%147 = OpCompositeExtract %13 %143 3
%148 = OpFAdd %13 %144 %121
%149 = OpFAdd %13 %145 %123
%150 = OpFAdd %13 %146 %125
%151 = OpFAdd %13 %147 %127
%152 = OpCompositeConstruct %26 %148 %149 %150 %151
OpImageWrite %142 %54 %152 MakeTexelAvailable|NonPrivateTexel %69
%154 = OpAccessChain %153 %21 %80
%155 = OpLoad %18 %154
%156 = OpImageRead %26 %155 %54 MakeTexelVisible|NonPrivateTexel %69
%157 = OpCompositeExtract %13 %156 0
%158 = OpCompositeExtract %13 %156 1
%159 = OpCompositeExtract %13 %156 2
%160 = OpCompositeExtract %13 %156 3
%161 = OpFAdd %13 %157 %121
%162 = OpFAdd %13 %158 %123
%163 = OpFAdd %13 %159 %125
%164 = OpFAdd %13 %160 %127
%165 = OpCompositeConstruct %26 %161 %162 %163 %164
OpImageWrite %155 %54 %165 MakeTexelAvailable|NonPrivateTexel %69
%167 = OpAccessChain %166 %25 %56
%168 = OpLoad %22 %167
%171 = OpCompositeConstruct %170 %47 %48
%169 = OpImageRead %26 %168 %171 MakeTexelVisible|NonPrivateTexel %69
%172 = OpCompositeExtract %13 %169 0
%173 = OpCompositeExtract %13 %169 1
%174 = OpCompositeExtract %13 %169 2
%175 = OpCompositeExtract %13 %169 3
%176 = OpFAdd %13 %172 %121
%177 = OpFAdd %13 %173 %123
%178 = OpFAdd %13 %174 %125
%179 = OpFAdd %13 %175 %127
%180 = OpCompositeConstruct %170 %47 %48
%181 = OpCompositeConstruct %26 %176 %177 %178 %179
OpImageWrite %168 %180 %181 MakeTexelAvailable|NonPrivateTexel %69
OpEndInvocationInterlockEXT
OpReturn
OpFunctionEnd
%61 = OpFunction %5 None %58
%59 = OpFunctionParameter %5
%60 = OpFunctionParameter %5
%62 = OpLabel
%63 = OpUDiv %5 %64 %60
%65 = OpBitwiseAnd %5 %59 %63
OpReturnValue %65
OpFunctionEnd
#endif
