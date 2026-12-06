// SPDX-License-Identifier: GPL-3.0-only
// 由 gen/gen_wrap.py 產生，不要手改
#define GEN_FN_COUNT 216
static const char *const kGenNames[GEN_FN_COUNT][3] = {
  {"vkQueueBindSparse"},
  {"vkCreateEvent"},
  {"vkDestroyEvent"},
  {"vkResetEvent"},
  {"vkCreateBufferView"},
  {"vkDestroyBufferView"},
  {"vkCmdSetPrimitiveRestartIndexEXT"},
  {"vkCmdSetAttachmentFeedbackLoopEnableEXT"},
  {"vkCmdSetLineWidth"},
  {"vkCmdSetDepthBounds"},
  {"vkCmdSetStencilCompareMask"},
  {"vkCmdSetStencilWriteMask"},
  {"vkCmdSetStencilReference"},
  {"vkCmdDrawMultiEXT"},
  {"vkCmdDrawMultiIndexedEXT"},
  {"vkCmdDrawIndirect"},
  {"vkCmdDrawIndexedIndirect"},
  {"vkCmdDispatchIndirect"},
  {"vkCmdSubpassShadingHUAWEI"},
  {"vkCmdDrawClusterHUAWEI"},
  {"vkCmdDrawClusterIndirectHUAWEI"},
  {"vkCmdUpdatePipelineIndirectBufferNV"},
  {"vkCmdCopyMemoryIndirectNV"},
  {"vkCmdCopyMemoryIndirectKHR"},
  {"vkCmdCopyMemoryToImageIndirectNV"},
  {"vkCmdCopyMemoryToImageIndirectKHR"},
  {"vkCmdResolveImage"},
  {"vkCmdSetEvent"},
  {"vkCmdResetEvent"},
  {"vkCmdWaitEvents"},
  {"vkCmdBeginConditionalRenderingEXT"},
  {"vkCmdEndConditionalRenderingEXT"},
  {"vkCmdBeginCustomResolveEXT"},
  {"vkCmdDebugMarkerBeginEXT"},
  {"vkCmdDebugMarkerEndEXT"},
  {"vkCmdDebugMarkerInsertEXT"},
  {"vkCmdExecuteGeneratedCommandsNV"},
  {"vkCmdPreprocessGeneratedCommandsNV"},
  {"vkCmdBindPipelineShaderGroupNV"},
  {"vkCmdExecuteGeneratedCommandsEXT"},
  {"vkCmdPreprocessGeneratedCommandsEXT"},
  {"vkCmdPushDescriptorSet", "vkCmdPushDescriptorSetKHR"},
  {"vkCmdSetDeviceMask", "vkCmdSetDeviceMaskKHR"},
  {"vkCmdDispatchBase", "vkCmdDispatchBaseKHR"},
  {"vkCmdSetViewportWScalingNV"},
  {"vkCmdSetDiscardRectangleEXT"},
  {"vkCmdSetDiscardRectangleEnableEXT"},
  {"vkCmdSetDiscardRectangleModeEXT"},
  {"vkCmdSetSampleLocationsEXT"},
  {"vkCreateSamplerYcbcrConversion", "vkCreateSamplerYcbcrConversionKHR"},
  {"vkDestroySamplerYcbcrConversion", "vkDestroySamplerYcbcrConversionKHR"},
  {"vkCmdBeginDebugUtilsLabelEXT"},
  {"vkCmdEndDebugUtilsLabelEXT"},
  {"vkCmdInsertDebugUtilsLabelEXT"},
  {"vkCmdWriteBufferMarkerAMD"},
  {"vkCreateRenderPass2", "vkCreateRenderPass2KHR"},
  {"vkCmdDrawIndirectCount", "vkCmdDrawIndirectCountKHR", "vkCmdDrawIndirectCountAMD"},
  {"vkCmdDrawIndexedIndirectCount", "vkCmdDrawIndexedIndirectCountKHR", "vkCmdDrawIndexedIndirectCountAMD"},
  {"vkCmdSetCheckpointNV"},
  {"vkCmdBindTransformFeedbackBuffersEXT"},
  {"vkCmdBeginTransformFeedbackEXT"},
  {"vkCmdEndTransformFeedbackEXT"},
  {"vkCmdBeginQueryIndexedEXT"},
  {"vkCmdEndQueryIndexedEXT"},
  {"vkCmdDrawIndirectByteCountEXT"},
  {"vkCmdSetExclusiveScissorNV"},
  {"vkCmdSetExclusiveScissorEnableNV"},
  {"vkCmdBindShadingRateImageNV"},
  {"vkCmdSetViewportShadingRatePaletteNV"},
  {"vkCmdSetCoarseSampleOrderNV"},
  {"vkCmdDrawMeshTasksNV"},
  {"vkCmdDrawMeshTasksIndirectNV"},
  {"vkCmdDrawMeshTasksIndirectCountNV"},
  {"vkCmdDrawMeshTasksEXT"},
  {"vkCmdDrawMeshTasksIndirectEXT"},
  {"vkCmdDrawMeshTasksIndirectCountEXT"},
  {"vkCmdBindInvocationMaskHUAWEI"},
  {"vkCmdCopyAccelerationStructureNV"},
  {"vkCmdCopyAccelerationStructureKHR"},
  {"vkCmdCopyAccelerationStructureToMemoryKHR"},
  {"vkCmdCopyMemoryToAccelerationStructureKHR"},
  {"vkCmdWriteAccelerationStructuresPropertiesKHR"},
  {"vkCmdWriteAccelerationStructuresPropertiesNV"},
  {"vkCmdBuildAccelerationStructureNV"},
  {"vkCmdTraceRaysKHR"},
  {"vkCmdTraceRaysNV"},
  {"vkCmdTraceRaysIndirectKHR"},
  {"vkCmdTraceRaysIndirect2KHR"},
  {"vkCmdBuildClusterAccelerationStructureIndirectNV"},
  {"vkCmdSetRayTracingPipelineStackSizeKHR"},
  {"vkGetImageViewHandleNVX"},
  {"vkGetImageViewAddressNVX"},
  {"vkCmdSetPerformanceMarkerINTEL"},
  {"vkCmdSetPerformanceStreamMarkerINTEL"},
  {"vkCmdSetPerformanceOverrideINTEL"},
  {"vkCmdSetLineStipple", "vkCmdSetLineStippleKHR", "vkCmdSetLineStippleEXT"},
  {"vkCmdBuildAccelerationStructuresKHR"},
  {"vkCmdBuildAccelerationStructuresIndirectKHR"},
  {"vkCmdBindIndexBuffer2", "vkCmdBindIndexBuffer2KHR"},
  {"vkCmdBindVertexBuffers2", "vkCmdBindVertexBuffers2EXT"},
  {"vkCmdSetDepthBoundsTestEnable", "vkCmdSetDepthBoundsTestEnableEXT"},
  {"vkCmdSetPatchControlPointsEXT"},
  {"vkCmdSetLogicOpEXT"},
  {"vkCmdSetTessellationDomainOriginEXT"},
  {"vkCmdSetDepthClampEnableEXT"},
  {"vkCmdSetPolygonModeEXT"},
  {"vkCmdSetRasterizationSamplesEXT"},
  {"vkCmdSetSampleMaskEXT"},
  {"vkCmdSetAlphaToCoverageEnableEXT"},
  {"vkCmdSetAlphaToOneEnableEXT"},
  {"vkCmdSetLogicOpEnableEXT"},
  {"vkCmdSetRasterizationStreamEXT"},
  {"vkCmdSetConservativeRasterizationModeEXT"},
  {"vkCmdSetExtraPrimitiveOverestimationSizeEXT"},
  {"vkCmdSetDepthClipEnableEXT"},
  {"vkCmdSetSampleLocationsEnableEXT"},
  {"vkCmdSetColorBlendAdvancedEXT"},
  {"vkCmdSetProvokingVertexModeEXT"},
  {"vkCmdSetLineRasterizationModeEXT"},
  {"vkCmdSetLineStippleEnableEXT"},
  {"vkCmdSetDepthClipNegativeOneToOneEXT"},
  {"vkCmdSetViewportWScalingEnableNV"},
  {"vkCmdSetViewportSwizzleNV"},
  {"vkCmdSetCoverageToColorEnableNV"},
  {"vkCmdSetCoverageToColorLocationNV"},
  {"vkCmdSetCoverageModulationModeNV"},
  {"vkCmdSetCoverageModulationTableEnableNV"},
  {"vkCmdSetCoverageModulationTableNV"},
  {"vkCmdSetShadingRateImageEnableNV"},
  {"vkCmdSetCoverageReductionModeNV"},
  {"vkCmdSetRepresentativeFragmentTestEnableNV"},
  {"vkCmdResolveImage2", "vkCmdResolveImage2KHR"},
  {"vkCmdSetFragmentShadingRateKHR"},
  {"vkCmdSetFragmentShadingRateEnumNV"},
  {"vkCmdSetVertexInputEXT"},
  {"vkCmdSetColorWriteEnableEXT"},
  {"vkCmdSetEvent2", "vkCmdSetEvent2KHR"},
  {"vkCmdResetEvent2", "vkCmdResetEvent2KHR"},
  {"vkCmdWaitEvents2", "vkCmdWaitEvents2KHR"},
  {"vkCmdWriteTimestamp2", "vkCmdWriteTimestamp2KHR"},
  {"vkCmdWriteBufferMarker2AMD"},
  {"vkCopyMemoryToImage", "vkCopyMemoryToImageEXT"},
  {"vkCopyImageToMemory", "vkCopyImageToMemoryEXT"},
  {"vkCopyImageToImage", "vkCopyImageToImageEXT"},
  {"vkTransitionImageLayout", "vkTransitionImageLayoutEXT"},
  {"vkCmdDecodeVideoKHR"},
  {"vkCmdBeginVideoCodingKHR"},
  {"vkCmdControlVideoCodingKHR"},
  {"vkCmdEndVideoCodingKHR"},
  {"vkCmdEncodeVideoKHR"},
  {"vkCmdDecompressMemoryNV"},
  {"vkCmdDecompressMemoryIndirectCountNV"},
  {"vkCmdBuildPartitionedAccelerationStructuresNV"},
  {"vkCmdDecompressMemoryEXT"},
  {"vkCmdDecompressMemoryIndirectCountEXT"},
  {"vkCmdCuLaunchKernelNVX"},
  {"vkGetDescriptorEXT"},
  {"vkCmdBindDescriptorBuffersEXT"},
  {"vkCmdSetDescriptorBufferOffsetsEXT"},
  {"vkCmdBindDescriptorBufferEmbeddedSamplersEXT"},
  {"vkCmdEndRendering2KHR", "vkCmdEndRendering2EXT"},
  {"vkCmdBuildMicromapsEXT"},
  {"vkCmdCopyMicromapEXT"},
  {"vkCmdCopyMicromapToMemoryEXT"},
  {"vkCmdCopyMemoryToMicromapEXT"},
  {"vkCmdWriteMicromapsPropertiesEXT"},
  {"vkCmdBindTileMemoryQCOM"},
  {"vkCmdOpticalFlowExecuteNV"},
  {"vkCmdSetDepthBias2EXT"},
  {"vkCmdBindShadersEXT"},
  {"vkCmdBeginGpaSessionAMD"},
  {"vkCmdEndGpaSessionAMD"},
  {"vkCmdBeginGpaSampleAMD"},
  {"vkCmdEndGpaSampleAMD"},
  {"vkCmdCopyGpaSessionResultsAMD"},
  {"vkCmdSetDescriptorBufferOffsets2EXT"},
  {"vkCmdBindDescriptorBufferEmbeddedSamplers2EXT"},
  {"vkCmdSetRenderingAttachmentLocations", "vkCmdSetRenderingAttachmentLocationsKHR"},
  {"vkCmdSetRenderingInputAttachmentIndices", "vkCmdSetRenderingInputAttachmentIndicesKHR"},
  {"vkCmdSetDepthClampRangeEXT"},
  {"vkCmdConvertCooperativeVectorMatrixNV"},
  {"vkCmdDispatchTileQCOM"},
  {"vkCmdBeginPerTileExecutionQCOM"},
  {"vkCmdEndPerTileExecutionQCOM"},
  {"vkCmdBeginShaderInstrumentationARM"},
  {"vkCmdEndShaderInstrumentationARM"},
  {"vkCmdCopyTensorARM"},
  {"vkCmdDispatchDataGraphARM"},
  {"vkCmdSetComputeOccupancyPriorityNV"},
  {"vkWriteSamplerDescriptorsEXT"},
  {"vkWriteResourceDescriptorsEXT"},
  {"vkCmdBindSamplerHeapEXT"},
  {"vkCmdBindResourceHeapEXT"},
  {"vkCmdPushDataEXT"},
  {"vkCmdCopyMemoryKHR"},
  {"vkCmdCopyMemoryToImageKHR"},
  {"vkCmdCopyImageToMemoryKHR"},
  {"vkCmdUpdateMemoryKHR"},
  {"vkCmdFillMemoryKHR"},
  {"vkCmdCopyQueryPoolResultsToMemoryKHR"},
  {"vkCmdBeginConditionalRendering2EXT"},
  {"vkCmdBindTransformFeedbackBuffers2EXT"},
  {"vkCmdBeginTransformFeedback2EXT"},
  {"vkCmdEndTransformFeedback2EXT"},
  {"vkCmdDrawIndirectByteCount2EXT"},
  {"vkCmdWriteMarkerToMemoryAMD"},
  {"vkCmdBindIndexBuffer3KHR"},
  {"vkCmdBindVertexBuffers3KHR"},
  {"vkCmdDrawIndirect2KHR"},
  {"vkCmdDrawIndexedIndirect2KHR"},
  {"vkCmdDrawIndirectCount2KHR"},
  {"vkCmdDrawIndexedIndirectCount2KHR"},
  {"vkCmdDrawMeshTasksIndirect2EXT"},
  {"vkCmdDrawMeshTasksIndirectCount2EXT"},
  {"vkCmdDispatchIndirect2KHR"},
  {"vkCmdSetDispatchParametersARM"},
};


size_t gen_chain_size(VkStructureType st) {
  switch (st) {
    case VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO: return sizeof(VkBufferUsageFlags2CreateInfo);
    case VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO: return sizeof(VkPipelineLayoutCreateInfo);
    case VK_STRUCTURE_TYPE_PUSH_CONSTANT_BANK_INFO_NV: return sizeof(VkPushConstantBankInfoNV);
    case VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT: return sizeof(VkSampleLocationsInfoEXT);
    case VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK: return sizeof(VkWriteDescriptorSetInlineUniformBlock);
    case VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO: return sizeof(VkDescriptorSetLayoutBindingFlagsCreateInfo);
    case VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE: return sizeof(VkSubpassDescriptionDepthStencilResolve);
    case VK_STRUCTURE_TYPE_RENDER_PASS_FRAGMENT_DENSITY_MAP_CREATE_INFO_EXT: return sizeof(VkRenderPassFragmentDensityMapCreateInfoEXT);
    case VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_STENCIL_LAYOUT: return sizeof(VkAttachmentReferenceStencilLayout);
    case VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_STENCIL_LAYOUT: return sizeof(VkAttachmentDescriptionStencilLayout);
    case VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_PARTITIONED_ACCELERATION_STRUCTURE_NV: return sizeof(VkWriteDescriptorSetPartitionedAccelerationStructureNV);
    case VK_STRUCTURE_TYPE_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR: return sizeof(VkFragmentShadingRateAttachmentInfoKHR);
    case VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT: return sizeof(VkMutableDescriptorTypeCreateInfoEXT);
    case VK_STRUCTURE_TYPE_MEMORY_BARRIER_2: return sizeof(VkMemoryBarrier2);
    case VK_STRUCTURE_TYPE_MEMORY_BARRIER_ACCESS_FLAGS_3_KHR: return sizeof(VkMemoryBarrierAccessFlags3KHR);
    case VK_STRUCTURE_TYPE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_INFO_EXT: return sizeof(VkMultisampledRenderToSingleSampledInfoEXT);
    case VK_STRUCTURE_TYPE_RENDER_PASS_CREATION_CONTROL_EXT: return sizeof(VkRenderPassCreationControlEXT);
    case VK_STRUCTURE_TYPE_RENDER_PASS_CREATION_FEEDBACK_CREATE_INFO_EXT: return sizeof(VkRenderPassCreationFeedbackCreateInfoEXT);
    case VK_STRUCTURE_TYPE_RENDER_PASS_SUBPASS_FEEDBACK_CREATE_INFO_EXT: return sizeof(VkRenderPassSubpassFeedbackCreateInfoEXT);
    case VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXT: return sizeof(VkExternalMemoryAcquireUnmodifiedEXT);
    case VK_STRUCTURE_TYPE_RESOLVE_IMAGE_MODE_INFO_KHR: return sizeof(VkResolveImageModeInfoKHR);
    case VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT: return sizeof(VkDepthBiasRepresentationInfoEXT);
    case VK_STRUCTURE_TYPE_TILE_MEMORY_SIZE_INFO_QCOM: return sizeof(VkTileMemorySizeInfoQCOM);
    case VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_YCBCR_DEGAMMA_CREATE_INFO_QCOM: return sizeof(VkSamplerYcbcrConversionYcbcrDegammaCreateInfoQCOM);
    case VK_STRUCTURE_TYPE_RENDER_PASS_TILE_SHADING_CREATE_INFO_QCOM: return sizeof(VkRenderPassTileShadingCreateInfoQCOM);
    case VK_STRUCTURE_TYPE_MEMORY_RANGE_BARRIERS_INFO_KHR: return sizeof(VkMemoryRangeBarriersInfoKHR);
    default: return 0;
  }
}
void gen_chain_tx(GenTx &t, VkBaseOutStructure *p) {
  switch (p->sType) {
    case VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO: gtx(t, *(VkPipelineLayoutCreateInfo *) p); break;
    case VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE: gtx(t, *(VkSubpassDescriptionDepthStencilResolve *) p); break;
    case VK_STRUCTURE_TYPE_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR: gtx(t, *(VkFragmentShadingRateAttachmentInfoKHR *) p); break;
    case VK_STRUCTURE_TYPE_MEMORY_RANGE_BARRIERS_INFO_KHR: gtx(t, *(VkMemoryRangeBarriersInfoKHR *) p); break;
    default: break;
  }
}

void gtx(GenTx &t, VkEventCreateInfo &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkBufferViewCreateInfo &s) {
  s.pNext = t.chain(s.pNext);
  s.buffer = t.h(s.buffer);
}
void gtx(GenTx &t, VkMemoryBarrier &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkBufferMemoryBarrier &s) {
  s.pNext = t.chain(s.pNext);
  s.buffer = t.h(s.buffer);
}
void gtx(GenTx &t, VkImageMemoryBarrier &s) {
  s.pNext = t.chain(s.pNext);
  s.image = t.h(s.image);
}
void gtx(GenTx &t, VkDescriptorImageInfo &s) {
  s.sampler = t.h(s.sampler);
  s.imageView = t.h(s.imageView);
}
void gtx(GenTx &t, VkDescriptorBufferInfo &s) {
  s.buffer = t.h(s.buffer);
}
void gtx(GenTx &t, VkSampleLocationsInfoEXT &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkSamplerYcbcrConversionCreateInfo &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkRenderPassCreateInfo2 &s) {
  s.pNext = t.chain(s.pNext);
  s.pAttachments = t.arr(s.pAttachments, s.attachmentCount);
  s.pSubpasses = t.arr(s.pSubpasses, s.subpassCount);
  s.pDependencies = t.arr(s.pDependencies, s.dependencyCount);
}
void gtx(GenTx &t, VkAttachmentDescription2 &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkSubpassDescription2 &s) {
  s.pNext = t.chain(s.pNext);
  s.pInputAttachments = t.arr(s.pInputAttachments, s.inputAttachmentCount);
  s.pColorAttachments = t.arr(s.pColorAttachments, s.colorAttachmentCount);
  s.pResolveAttachments = t.arr(s.pResolveAttachments, s.colorAttachmentCount);
  s.pDepthStencilAttachment = t.arr(s.pDepthStencilAttachment, 1);
}
void gtx(GenTx &t, VkAttachmentReference2 &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkSubpassDependency2 &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkResolveImageInfo2 &s) {
  s.pNext = t.chain(s.pNext);
  s.srcImage = t.h(s.srcImage);
  s.dstImage = t.h(s.dstImage);
  s.pRegions = t.arr(s.pRegions, s.regionCount);
}
void gtx(GenTx &t, VkImageResolve2 &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkVertexInputBindingDescription2EXT &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkVertexInputAttributeDescription2EXT &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkDependencyInfo &s) {
  s.pNext = t.chain(s.pNext);
  s.pMemoryBarriers = t.arr(s.pMemoryBarriers, s.memoryBarrierCount);
  s.pBufferMemoryBarriers = t.arr(s.pBufferMemoryBarriers, s.bufferMemoryBarrierCount);
  s.pImageMemoryBarriers = t.arr(s.pImageMemoryBarriers, s.imageMemoryBarrierCount);
}
void gtx(GenTx &t, VkMemoryBarrier2 &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkBufferMemoryBarrier2 &s) {
  s.pNext = t.chain(s.pNext);
  s.buffer = t.h(s.buffer);
}
void gtx(GenTx &t, VkImageMemoryBarrier2 &s) {
  s.pNext = t.chain(s.pNext);
  s.image = t.h(s.image);
}
void gtx(GenTx &t, VkDepthBiasInfoEXT &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkRenderingAttachmentLocationInfo &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkRenderingInputAttachmentIndexInfo &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkPushConstantsInfo &s) {
  s.pNext = t.chain(s.pNext);
  s.layout = t.h(s.layout);
}
void gtx(GenTx &t, VkPushDescriptorSetInfo &s) {
  s.pNext = t.chain(s.pNext);
  s.layout = t.h(s.layout);
  s.pDescriptorWrites = t.arr(s.pDescriptorWrites, s.descriptorWriteCount);
}
void gtx(GenTx &t, VkBindDescriptorSetsInfo &s) {
  s.pNext = t.chain(s.pNext);
  s.layout = t.h(s.layout);
  s.pDescriptorSets = t.arr(s.pDescriptorSets, s.descriptorSetCount);
}
void gtx(GenTx &t, VkDescriptorSetLayoutCreateInfo &s) {
  s.pNext = t.chain(s.pNext);
  s.pBindings = t.arr(s.pBindings, s.bindingCount);
}
void gtx(GenTx &t, VkBufferUsageFlags2CreateInfo &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkPipelineLayoutCreateInfo &s) {
  s.pNext = t.chain(s.pNext);
  s.pSetLayouts = t.arr(s.pSetLayouts, s.setLayoutCount);
}
void gtx(GenTx &t, VkPushConstantBankInfoNV &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkWriteDescriptorSetInlineUniformBlock &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkDescriptorSetLayoutBindingFlagsCreateInfo &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkSubpassDescriptionDepthStencilResolve &s) {
  s.pNext = t.chain(s.pNext);
  s.pDepthStencilResolveAttachment = t.arr(s.pDepthStencilResolveAttachment, 1);
}
void gtx(GenTx &t, VkRenderPassFragmentDensityMapCreateInfoEXT &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkAttachmentReferenceStencilLayout &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkAttachmentDescriptionStencilLayout &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkWriteDescriptorSetPartitionedAccelerationStructureNV &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkFragmentShadingRateAttachmentInfoKHR &s) {
  s.pNext = t.chain(s.pNext);
  s.pFragmentShadingRateAttachment = t.arr(s.pFragmentShadingRateAttachment, 1);
}
void gtx(GenTx &t, VkMutableDescriptorTypeCreateInfoEXT &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkMemoryBarrierAccessFlags3KHR &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkMultisampledRenderToSingleSampledInfoEXT &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkRenderPassCreationControlEXT &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkRenderPassCreationFeedbackCreateInfoEXT &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkRenderPassSubpassFeedbackCreateInfoEXT &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkExternalMemoryAcquireUnmodifiedEXT &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkResolveImageModeInfoKHR &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkDepthBiasRepresentationInfoEXT &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkTileMemorySizeInfoQCOM &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkSamplerYcbcrConversionYcbcrDegammaCreateInfoQCOM &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkRenderPassTileShadingCreateInfoQCOM &s) {
  s.pNext = t.chain(s.pNext);
}
void gtx(GenTx &t, VkMemoryRangeBarriersInfoKHR &s) {
  s.pNext = t.chain(s.pNext);
  s.pMemoryRangeBarriers = t.arr(s.pMemoryRangeBarriers, s.memoryRangeBarrierCount);
}
void gtx(GenTx &t, VkMemoryRangeBarrierKHR &s) {
  s.pNext = t.chain(s.pNext);
}
