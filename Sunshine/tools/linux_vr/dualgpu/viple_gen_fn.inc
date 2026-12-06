// SPDX-License-Identifier: GPL-3.0-only
// 由 gen/gen_wrap.py 產生，不要手改
VKAPI_ATTR VkResult VKAPI_CALL gx_QueueBindSparse(VkQueue queue, uint32_t bindInfoCount, const VkBindSparseInfo* pBindInfo, VkFence fence) {
  hit("vkQueueBindSparse");
  split_disable("vkQueueBindSparse");
  return ((PFN_vkQueueBindSparse) gen_a(0))(queue, bindInfoCount, pBindInfo, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CreateEvent(VkDevice device, const VkEventCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkEvent* pEvent) {
  std::lock_guard lk(g.mu);
  hit("vkCreateEvent");
  ensure_b();
  VkResult r = ((PFN_vkCreateEvent) gen_a(1))(device, pCreateInfo, pAllocator, pEvent);

  if (r == VK_SUCCESS && g.dev_b) {
    GenTx t;
    VkEvent bh = VK_NULL_HANDLE;
    auto *bi = t.arr(pCreateInfo, 1);
    auto f = (PFN_vkCreateEvent) gen_b(1);
    if (t.ok && f && f(g.dev_b, bi, nullptr, &bh) == VK_SUCCESS) g.gen_obj[1][K(*pEvent)] = K(bh);
    else miss("vkCreateEvent");
  }
  return r;
}

VKAPI_ATTR void VKAPI_CALL gx_DestroyEvent(VkDevice device, VkEvent event, const VkAllocationCallbacks* pAllocator) {
  std::lock_guard lk(g.mu);
  hit("vkDestroyEvent");
  auto it = g.gen_obj[1].find(K(event));
  if (it != g.gen_obj[1].end()) {
    if (auto f = (PFN_vkDestroyEvent) gen_b(2)) s1b_defer([f, d = g.dev_b, b = as_h<VkEvent>(it->second)] { f(d, b, nullptr); });
    g.gen_obj[1].erase(it);
  }

  ((PFN_vkDestroyEvent) gen_a(2))(device, event, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_ResetEvent(VkDevice device, VkEvent event) {
  std::lock_guard lk(g.mu);
  hit("vkResetEvent");
  GenTx t;
  auto bh = t.h(event);
  auto f = (PFN_vkResetEvent) gen_b(3);
  if (t.ok && bh && f) f(g.dev_b, bh);
  return ((PFN_vkResetEvent) gen_a(3))(device, event);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CreateBufferView(VkDevice device, const VkBufferViewCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkBufferView* pView) {
  std::lock_guard lk(g.mu);
  hit("vkCreateBufferView");
  ensure_b();
  VkResult r = ((PFN_vkCreateBufferView) gen_a(4))(device, pCreateInfo, pAllocator, pView);
  if (r == VK_SUCCESS) obj_new(3, K(*pView));
  if (r == VK_SUCCESS && g.dev_b) {
    GenTx t;
    VkBufferView bh = VK_NULL_HANDLE;
    auto *bi = t.arr(pCreateInfo, 1);
    auto f = (PFN_vkCreateBufferView) gen_b(4);
    if (t.ok && f && f(g.dev_b, bi, nullptr, &bh) == VK_SUCCESS) g.gen_obj[0][K(*pView)] = K(bh);
    else miss("vkCreateBufferView");
  }
  return r;
}

VKAPI_ATTR void VKAPI_CALL gx_DestroyBufferView(VkDevice device, VkBufferView bufferView, const VkAllocationCallbacks* pAllocator) {
  std::lock_guard lk(g.mu);
  hit("vkDestroyBufferView");
  auto it = g.gen_obj[0].find(K(bufferView));
  if (it != g.gen_obj[0].end()) {
    if (auto f = (PFN_vkDestroyBufferView) gen_b(5)) s1b_defer([f, d = g.dev_b, b = as_h<VkBufferView>(it->second)] { f(d, b, nullptr); });
    g.gen_obj[0].erase(it);
  }
  obj_dead(3, K(bufferView));
  ((PFN_vkDestroyBufferView) gen_a(5))(device, bufferView, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetPrimitiveRestartIndexEXT(VkCommandBuffer commandBuffer, uint32_t primitiveRestartIndex) {
  hit("vkCmdSetPrimitiveRestartIndexEXT");
  split_disable("vkCmdSetPrimitiveRestartIndexEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetPrimitiveRestartIndexEXT) gen_a(6))(commandBuffer, primitiveRestartIndex);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetAttachmentFeedbackLoopEnableEXT(VkCommandBuffer commandBuffer, VkImageAspectFlags aspectMask) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetAttachmentFeedbackLoopEnableEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetAttachmentFeedbackLoopEnableEXT) gen_b(7);
    if (f) bq_call(f, c->b, aspectMask);
    else b_state_bad(c, "vkCmdSetAttachmentFeedbackLoopEnableEXT");
  }
  ((PFN_vkCmdSetAttachmentFeedbackLoopEnableEXT) gen_a(7))(commandBuffer, aspectMask);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetLineWidth(VkCommandBuffer commandBuffer, float lineWidth) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetLineWidth");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetLineWidth) gen_b(8);
    if (f) bq_call(f, c->b, lineWidth);
    else b_state_bad(c, "vkCmdSetLineWidth");
  }
  ((PFN_vkCmdSetLineWidth) gen_a(8))(commandBuffer, lineWidth);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDepthBounds(VkCommandBuffer commandBuffer, float minDepthBounds, float maxDepthBounds) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetDepthBounds");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetDepthBounds) gen_b(9);
    if (f) bq_call(f, c->b, minDepthBounds, maxDepthBounds);
    else b_state_bad(c, "vkCmdSetDepthBounds");
  }
  ((PFN_vkCmdSetDepthBounds) gen_a(9))(commandBuffer, minDepthBounds, maxDepthBounds);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetStencilCompareMask(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t compareMask) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetStencilCompareMask");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetStencilCompareMask) gen_b(10);
    if (f) bq_call(f, c->b, faceMask, compareMask);
    else b_state_bad(c, "vkCmdSetStencilCompareMask");
  }
  ((PFN_vkCmdSetStencilCompareMask) gen_a(10))(commandBuffer, faceMask, compareMask);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetStencilWriteMask(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t writeMask) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetStencilWriteMask");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetStencilWriteMask) gen_b(11);
    if (f) bq_call(f, c->b, faceMask, writeMask);
    else b_state_bad(c, "vkCmdSetStencilWriteMask");
  }
  ((PFN_vkCmdSetStencilWriteMask) gen_a(11))(commandBuffer, faceMask, writeMask);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetStencilReference(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t reference) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetStencilReference");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetStencilReference) gen_b(12);
    if (f) bq_call(f, c->b, faceMask, reference);
    else b_state_bad(c, "vkCmdSetStencilReference");
  }
  ((PFN_vkCmdSetStencilReference) gen_a(12))(commandBuffer, faceMask, reference);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawMultiEXT(VkCommandBuffer commandBuffer, uint32_t drawCount, const VkMultiDrawInfoEXT* pVertexInfo, uint32_t instanceCount, uint32_t firstInstance, uint32_t stride) {
  std::unique_lock lk(g.mu);
  hit("vkCmdDrawMultiEXT");
  Cb *c = cb_of(commandBuffer);
  split_prepare_read(lk, c, commandBuffer, VK_NULL_HANDLE);
  bool to_a = true, to_b = false;
  split_draw_flags(c, &to_a, &to_b);
  if (c) c->rp_draws++;
  if (to_b) {
    auto f = (PFN_vkCmdDrawMultiEXT) gen_b(13);
    if (f) bq_drain(), f(c->b, drawCount, pVertexInfo, instanceCount, firstInstance, stride);
    else b_state_bad(c, "vkCmdDrawMultiEXT");
  }
  if (to_a) ((PFN_vkCmdDrawMultiEXT) gen_a(13))(commandBuffer, drawCount, pVertexInfo, instanceCount, firstInstance, stride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawMultiIndexedEXT(VkCommandBuffer commandBuffer, uint32_t drawCount, const VkMultiDrawIndexedInfoEXT* pIndexInfo, uint32_t instanceCount, uint32_t firstInstance, uint32_t stride, const int32_t* pVertexOffset) {
  std::unique_lock lk(g.mu);
  hit("vkCmdDrawMultiIndexedEXT");
  Cb *c = cb_of(commandBuffer);
  split_prepare_read(lk, c, commandBuffer, VK_NULL_HANDLE);
  bool to_a = true, to_b = false;
  split_draw_flags(c, &to_a, &to_b);
  if (c) c->rp_draws++;
  if (to_b) {
    auto f = (PFN_vkCmdDrawMultiIndexedEXT) gen_b(14);
    if (f) bq_drain(), f(c->b, drawCount, pIndexInfo, instanceCount, firstInstance, stride, pVertexOffset);
    else b_state_bad(c, "vkCmdDrawMultiIndexedEXT");
  }
  if (to_a) ((PFN_vkCmdDrawMultiIndexedEXT) gen_a(14))(commandBuffer, drawCount, pIndexInfo, instanceCount, firstInstance, stride, pVertexOffset);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride) {
  std::unique_lock lk(g.mu);
  hit("vkCmdDrawIndirect");
  Cb *c = cb_of(commandBuffer);
  split_prepare_read(lk, c, commandBuffer, VK_NULL_HANDLE);
  bool to_a = true, to_b = false;
  split_draw_flags(c, &to_a, &to_b);
  if (c) c->rp_draws++;
  if (to_b) {
    auto f = (PFN_vkCmdDrawIndirect) gen_b(15);
    GenTx t;
    auto v0 = t.h(buffer);
    if (t.skip) vs_gen_skip("vkCmdDrawIndirect");
    else if (t.ok && f) bq_call(f, c->b, v0, offset, drawCount, stride);
    else b_state_bad(c, "vkCmdDrawIndirect");
  }
  if (to_a) ((PFN_vkCmdDrawIndirect) gen_a(15))(commandBuffer, buffer, offset, drawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawIndexedIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride) {
  std::unique_lock lk(g.mu);
  hit("vkCmdDrawIndexedIndirect");
  Cb *c = cb_of(commandBuffer);
  split_prepare_read(lk, c, commandBuffer, VK_NULL_HANDLE);
  bool to_a = true, to_b = false;
  split_draw_flags(c, &to_a, &to_b);
  if (c) c->rp_draws++;
  if (to_b) {
    auto f = (PFN_vkCmdDrawIndexedIndirect) gen_b(16);
    GenTx t;
    auto v0 = t.h(buffer);
    if (t.skip) vs_gen_skip("vkCmdDrawIndexedIndirect");
    else if (t.ok && f) bq_call(f, c->b, v0, offset, drawCount, stride);
    else b_state_bad(c, "vkCmdDrawIndexedIndirect");
  }
  if (to_a) ((PFN_vkCmdDrawIndexedIndirect) gen_a(16))(commandBuffer, buffer, offset, drawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDispatchIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset) {
  std::unique_lock lk(g.mu);
  hit("vkCmdDispatchIndirect");
  Cb *c = cb_of(commandBuffer);
  split_prepare_read(lk, c, commandBuffer, VK_NULL_HANDLE);
  img_note_dispatch(c);
  bind_flush(c, true, true);
  const bool to_a = true;
  if (c && c->b_recording && c->b_ok) {
    auto f = (PFN_vkCmdDispatchIndirect) gen_b(17);
    GenTx t;
    auto v0 = t.h(buffer);
    if (t.skip) vs_gen_skip("vkCmdDispatchIndirect");
    else if (t.ok && f) bq_call(f, c->b, v0, offset);
    else b_state_bad(c, "vkCmdDispatchIndirect");
  }
  if (to_a) ((PFN_vkCmdDispatchIndirect) gen_a(17))(commandBuffer, buffer, offset);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSubpassShadingHUAWEI(VkCommandBuffer commandBuffer) {
  hit("vkCmdSubpassShadingHUAWEI");
  split_disable("vkCmdSubpassShadingHUAWEI");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSubpassShadingHUAWEI) gen_a(18))(commandBuffer);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawClusterHUAWEI(VkCommandBuffer commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) {
  hit("vkCmdDrawClusterHUAWEI");
  split_disable("vkCmdDrawClusterHUAWEI");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawClusterHUAWEI) gen_a(19))(commandBuffer, groupCountX, groupCountY, groupCountZ);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawClusterIndirectHUAWEI(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset) {
  hit("vkCmdDrawClusterIndirectHUAWEI");
  split_disable("vkCmdDrawClusterIndirectHUAWEI");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawClusterIndirectHUAWEI) gen_a(20))(commandBuffer, buffer, offset);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdUpdatePipelineIndirectBufferNV(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipeline pipeline) {
  hit("vkCmdUpdatePipelineIndirectBufferNV");
  split_disable("vkCmdUpdatePipelineIndirectBufferNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdUpdatePipelineIndirectBufferNV) gen_a(21))(commandBuffer, pipelineBindPoint, pipeline);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyMemoryIndirectNV(VkCommandBuffer commandBuffer, VkDeviceAddress copyBufferAddress, uint32_t copyCount, uint32_t stride) {
  hit("vkCmdCopyMemoryIndirectNV");
  split_disable("vkCmdCopyMemoryIndirectNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyMemoryIndirectNV) gen_a(22))(commandBuffer, copyBufferAddress, copyCount, stride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyMemoryIndirectKHR(VkCommandBuffer commandBuffer, const VkCopyMemoryIndirectInfoKHR* pCopyMemoryIndirectInfo) {
  hit("vkCmdCopyMemoryIndirectKHR");
  split_disable("vkCmdCopyMemoryIndirectKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyMemoryIndirectKHR) gen_a(23))(commandBuffer, pCopyMemoryIndirectInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyMemoryToImageIndirectNV(VkCommandBuffer commandBuffer, VkDeviceAddress copyBufferAddress, uint32_t copyCount, uint32_t stride, VkImage dstImage, VkImageLayout dstImageLayout, const VkImageSubresourceLayers* pImageSubresources) {
  hit("vkCmdCopyMemoryToImageIndirectNV");
  split_disable("vkCmdCopyMemoryToImageIndirectNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyMemoryToImageIndirectNV) gen_a(24))(commandBuffer, copyBufferAddress, copyCount, stride, dstImage, dstImageLayout, pImageSubresources);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyMemoryToImageIndirectKHR(VkCommandBuffer commandBuffer, const VkCopyMemoryToImageIndirectInfoKHR* pCopyMemoryToImageIndirectInfo) {
  hit("vkCmdCopyMemoryToImageIndirectKHR");
  split_disable("vkCmdCopyMemoryToImageIndirectKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyMemoryToImageIndirectKHR) gen_a(25))(commandBuffer, pCopyMemoryToImageIndirectInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdResolveImage(VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageResolve* pRegions) {
  std::lock_guard lk(g.mu);
  hit("vkCmdResolveImage");
  Cb *c = cb_of(commandBuffer);
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdResolveImage) gen_b(26);
    GenTx t;
    auto v0 = t.h(srcImage);
    auto v2 = t.h(dstImage);
    if (t.skip) vs_gen_skip("vkCmdResolveImage");
    else if (t.ok && f) bq_drain(), f(c->b, v0, srcImageLayout, v2, dstImageLayout, regionCount, pRegions);
    else b_state_bad(c, "vkCmdResolveImage");
  }
  ((PFN_vkCmdResolveImage) gen_a(26))(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
  for (uint32_t i = 0; pRegions && i < regionCount; i++) img_note_copy_ext(srcImage, dstImage, pRegions[i].srcSubresource, pRegions[i].dstSubresource, pRegions[i].srcOffset, pRegions[i].dstOffset, pRegions[i].extent);
  s1_note_present_src(srcImage, dstImage);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetEvent(VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags stageMask) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdSetEvent");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetEvent) gen_b(27);
    GenTx t;
    auto v0 = t.h(event);
    if (t.skip) vs_gen_skip("vkCmdSetEvent");
    else if (t.ok && f) bq_call(f, c->b, v0, stageMask);
    else b_state_bad(c, "vkCmdSetEvent");
  }
  ((PFN_vkCmdSetEvent) gen_a(27))(commandBuffer, event, stageMask);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdResetEvent(VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags stageMask) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdResetEvent");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdResetEvent) gen_b(28);
    GenTx t;
    auto v0 = t.h(event);
    if (t.skip) vs_gen_skip("vkCmdResetEvent");
    else if (t.ok && f) bq_call(f, c->b, v0, stageMask);
    else b_state_bad(c, "vkCmdResetEvent");
  }
  ((PFN_vkCmdResetEvent) gen_a(28))(commandBuffer, event, stageMask);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdWaitEvents(VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent* pEvents, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask, uint32_t memoryBarrierCount, const VkMemoryBarrier* pMemoryBarriers, uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier* pImageMemoryBarriers) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdWaitEvents");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdWaitEvents) gen_b(29);
    GenTx t;
    auto v1 = t.arr(pEvents, eventCount);
    auto v5 = t.arr(pMemoryBarriers, memoryBarrierCount);
    auto v7 = t.arr(pBufferMemoryBarriers, bufferMemoryBarrierCount);
    auto v9 = t.arr(pImageMemoryBarriers, imageMemoryBarrierCount);
    if (t.skip) vs_gen_skip("vkCmdWaitEvents");
    else if (t.ok && f) bq_drain(), f(c->b, eventCount, v1, srcStageMask, dstStageMask, memoryBarrierCount, v5, bufferMemoryBarrierCount, v7, imageMemoryBarrierCount, v9);
    else b_state_bad(c, "vkCmdWaitEvents");
  }
  ((PFN_vkCmdWaitEvents) gen_a(29))(commandBuffer, eventCount, pEvents, srcStageMask, dstStageMask, memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers, imageMemoryBarrierCount, pImageMemoryBarriers);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBeginConditionalRenderingEXT(VkCommandBuffer commandBuffer, const VkConditionalRenderingBeginInfoEXT* pConditionalRenderingBegin) {
  hit("vkCmdBeginConditionalRenderingEXT");
  split_disable("vkCmdBeginConditionalRenderingEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBeginConditionalRenderingEXT) gen_a(30))(commandBuffer, pConditionalRenderingBegin);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdEndConditionalRenderingEXT(VkCommandBuffer commandBuffer) {
  hit("vkCmdEndConditionalRenderingEXT");
  split_disable("vkCmdEndConditionalRenderingEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdEndConditionalRenderingEXT) gen_a(31))(commandBuffer);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBeginCustomResolveEXT(VkCommandBuffer commandBuffer, const VkBeginCustomResolveInfoEXT* pBeginCustomResolveInfo) {
  hit("vkCmdBeginCustomResolveEXT");
  split_disable("vkCmdBeginCustomResolveEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBeginCustomResolveEXT) gen_a(32))(commandBuffer, pBeginCustomResolveInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDebugMarkerBeginEXT(VkCommandBuffer commandBuffer, const VkDebugMarkerMarkerInfoEXT* pMarkerInfo) {
  hit("vkCmdDebugMarkerBeginEXT");
  ((PFN_vkCmdDebugMarkerBeginEXT) gen_a(33))(commandBuffer, pMarkerInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDebugMarkerEndEXT(VkCommandBuffer commandBuffer) {
  hit("vkCmdDebugMarkerEndEXT");
  ((PFN_vkCmdDebugMarkerEndEXT) gen_a(34))(commandBuffer);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDebugMarkerInsertEXT(VkCommandBuffer commandBuffer, const VkDebugMarkerMarkerInfoEXT* pMarkerInfo) {
  hit("vkCmdDebugMarkerInsertEXT");
  ((PFN_vkCmdDebugMarkerInsertEXT) gen_a(35))(commandBuffer, pMarkerInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdExecuteGeneratedCommandsNV(VkCommandBuffer commandBuffer, VkBool32 isPreprocessed, const VkGeneratedCommandsInfoNV* pGeneratedCommandsInfo) {
  hit("vkCmdExecuteGeneratedCommandsNV");
  split_disable("vkCmdExecuteGeneratedCommandsNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdExecuteGeneratedCommandsNV) gen_a(36))(commandBuffer, isPreprocessed, pGeneratedCommandsInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdPreprocessGeneratedCommandsNV(VkCommandBuffer commandBuffer, const VkGeneratedCommandsInfoNV* pGeneratedCommandsInfo) {
  hit("vkCmdPreprocessGeneratedCommandsNV");
  split_disable("vkCmdPreprocessGeneratedCommandsNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdPreprocessGeneratedCommandsNV) gen_a(37))(commandBuffer, pGeneratedCommandsInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindPipelineShaderGroupNV(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipeline pipeline, uint32_t groupIndex) {
  hit("vkCmdBindPipelineShaderGroupNV");
  split_disable("vkCmdBindPipelineShaderGroupNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindPipelineShaderGroupNV) gen_a(38))(commandBuffer, pipelineBindPoint, pipeline, groupIndex);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdExecuteGeneratedCommandsEXT(VkCommandBuffer commandBuffer, VkBool32 isPreprocessed, const VkGeneratedCommandsInfoEXT* pGeneratedCommandsInfo) {
  hit("vkCmdExecuteGeneratedCommandsEXT");
  split_disable("vkCmdExecuteGeneratedCommandsEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdExecuteGeneratedCommandsEXT) gen_a(39))(commandBuffer, isPreprocessed, pGeneratedCommandsInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdPreprocessGeneratedCommandsEXT(VkCommandBuffer commandBuffer, const VkGeneratedCommandsInfoEXT* pGeneratedCommandsInfo, VkCommandBuffer stateCommandBuffer) {
  hit("vkCmdPreprocessGeneratedCommandsEXT");
  split_disable("vkCmdPreprocessGeneratedCommandsEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdPreprocessGeneratedCommandsEXT) gen_a(40))(commandBuffer, pGeneratedCommandsInfo, stateCommandBuffer);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdPushDescriptorSet(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout, uint32_t set, uint32_t descriptorWriteCount, const VkWriteDescriptorSet* pDescriptorWrites) {
  std::lock_guard lk(g.mu);
  hit("vkCmdPushDescriptorSet");
  Cb *c = cb_of(commandBuffer);
  bind_flush(c, true, true);
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdPushDescriptorSet) gen_b(41);
    GenTx t;
    auto v1 = t.h(layout);
    auto v4 = t.arr(pDescriptorWrites, descriptorWriteCount);
    if (t.skip) vs_gen_skip("vkCmdPushDescriptorSet");
    else if (t.ok && f) bq_drain(), f(c->b, pipelineBindPoint, v1, set, descriptorWriteCount, v4);
    else b_state_bad(c, "vkCmdPushDescriptorSet");
  }
  ((PFN_vkCmdPushDescriptorSet) gen_a(41))(commandBuffer, pipelineBindPoint, layout, set, descriptorWriteCount, pDescriptorWrites);
  note_push_imgs(commandBuffer, descriptorWriteCount, pDescriptorWrites);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDeviceMask(VkCommandBuffer commandBuffer, uint32_t deviceMask) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetDeviceMask");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetDeviceMask) gen_b(42);
    if (f) bq_call(f, c->b, deviceMask);
    else b_state_bad(c, "vkCmdSetDeviceMask");
  }
  ((PFN_vkCmdSetDeviceMask) gen_a(42))(commandBuffer, deviceMask);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDispatchBase(VkCommandBuffer commandBuffer, uint32_t baseGroupX, uint32_t baseGroupY, uint32_t baseGroupZ, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) {
  std::unique_lock lk(g.mu);
  hit("vkCmdDispatchBase");
  Cb *c = cb_of(commandBuffer);
  split_prepare_read(lk, c, commandBuffer, VK_NULL_HANDLE);
  img_note_dispatch(c);
  bind_flush(c, true, true);
  const bool to_a = true;
  if (c && c->b_recording && c->b_ok) {
    auto f = (PFN_vkCmdDispatchBase) gen_b(43);
    if (f) bq_call(f, c->b, baseGroupX, baseGroupY, baseGroupZ, groupCountX, groupCountY, groupCountZ);
    else b_state_bad(c, "vkCmdDispatchBase");
  }
  if (to_a) ((PFN_vkCmdDispatchBase) gen_a(43))(commandBuffer, baseGroupX, baseGroupY, baseGroupZ, groupCountX, groupCountY, groupCountZ);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetViewportWScalingNV(VkCommandBuffer commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const VkViewportWScalingNV* pViewportWScalings) {
  hit("vkCmdSetViewportWScalingNV");
  split_disable("vkCmdSetViewportWScalingNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetViewportWScalingNV) gen_a(44))(commandBuffer, firstViewport, viewportCount, pViewportWScalings);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDiscardRectangleEXT(VkCommandBuffer commandBuffer, uint32_t firstDiscardRectangle, uint32_t discardRectangleCount, const VkRect2D* pDiscardRectangles) {
  hit("vkCmdSetDiscardRectangleEXT");
  split_disable("vkCmdSetDiscardRectangleEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetDiscardRectangleEXT) gen_a(45))(commandBuffer, firstDiscardRectangle, discardRectangleCount, pDiscardRectangles);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDiscardRectangleEnableEXT(VkCommandBuffer commandBuffer, VkBool32 discardRectangleEnable) {
  hit("vkCmdSetDiscardRectangleEnableEXT");
  split_disable("vkCmdSetDiscardRectangleEnableEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetDiscardRectangleEnableEXT) gen_a(46))(commandBuffer, discardRectangleEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDiscardRectangleModeEXT(VkCommandBuffer commandBuffer, VkDiscardRectangleModeEXT discardRectangleMode) {
  hit("vkCmdSetDiscardRectangleModeEXT");
  split_disable("vkCmdSetDiscardRectangleModeEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetDiscardRectangleModeEXT) gen_a(47))(commandBuffer, discardRectangleMode);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetSampleLocationsEXT(VkCommandBuffer commandBuffer, const VkSampleLocationsInfoEXT* pSampleLocationsInfo) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdSetSampleLocationsEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetSampleLocationsEXT) gen_b(48);
    GenTx t;
    auto v0 = t.arr(pSampleLocationsInfo, 1);
    if (t.skip) vs_gen_skip("vkCmdSetSampleLocationsEXT");
    else if (t.ok && f) bq_drain(), f(c->b, v0);
    else b_state_bad(c, "vkCmdSetSampleLocationsEXT");
  }
  ((PFN_vkCmdSetSampleLocationsEXT) gen_a(48))(commandBuffer, pSampleLocationsInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CreateSamplerYcbcrConversion(VkDevice device, const VkSamplerYcbcrConversionCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSamplerYcbcrConversion* pYcbcrConversion) {
  std::lock_guard lk(g.mu);
  hit("vkCreateSamplerYcbcrConversion");
  ensure_b();
  VkResult r = ((PFN_vkCreateSamplerYcbcrConversion) gen_a(49))(device, pCreateInfo, pAllocator, pYcbcrConversion);

  if (r == VK_SUCCESS && g.dev_b) {
    GenTx t;
    VkSamplerYcbcrConversion bh = VK_NULL_HANDLE;
    auto *bi = t.arr(pCreateInfo, 1);
    auto f = (PFN_vkCreateSamplerYcbcrConversion) gen_b(49);
    if (t.ok && f && f(g.dev_b, bi, nullptr, &bh) == VK_SUCCESS) g.gen_obj[2][K(*pYcbcrConversion)] = K(bh);
    else miss("vkCreateSamplerYcbcrConversion");
  }
  return r;
}

VKAPI_ATTR void VKAPI_CALL gx_DestroySamplerYcbcrConversion(VkDevice device, VkSamplerYcbcrConversion ycbcrConversion, const VkAllocationCallbacks* pAllocator) {
  std::lock_guard lk(g.mu);
  hit("vkDestroySamplerYcbcrConversion");
  auto it = g.gen_obj[2].find(K(ycbcrConversion));
  if (it != g.gen_obj[2].end()) {
    if (auto f = (PFN_vkDestroySamplerYcbcrConversion) gen_b(50)) s1b_defer([f, d = g.dev_b, b = as_h<VkSamplerYcbcrConversion>(it->second)] { f(d, b, nullptr); });
    g.gen_obj[2].erase(it);
  }

  ((PFN_vkDestroySamplerYcbcrConversion) gen_a(50))(device, ycbcrConversion, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBeginDebugUtilsLabelEXT(VkCommandBuffer commandBuffer, const VkDebugUtilsLabelEXT* pLabelInfo) {
  hit("vkCmdBeginDebugUtilsLabelEXT");
  ((PFN_vkCmdBeginDebugUtilsLabelEXT) gen_a(51))(commandBuffer, pLabelInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdEndDebugUtilsLabelEXT(VkCommandBuffer commandBuffer) {
  hit("vkCmdEndDebugUtilsLabelEXT");
  ((PFN_vkCmdEndDebugUtilsLabelEXT) gen_a(52))(commandBuffer);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdInsertDebugUtilsLabelEXT(VkCommandBuffer commandBuffer, const VkDebugUtilsLabelEXT* pLabelInfo) {
  hit("vkCmdInsertDebugUtilsLabelEXT");
  ((PFN_vkCmdInsertDebugUtilsLabelEXT) gen_a(53))(commandBuffer, pLabelInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdWriteBufferMarkerAMD(VkCommandBuffer commandBuffer, VkPipelineStageFlagBits pipelineStage, VkBuffer dstBuffer, VkDeviceSize dstOffset, uint32_t marker) {
  hit("vkCmdWriteBufferMarkerAMD");
  ((PFN_vkCmdWriteBufferMarkerAMD) gen_a(54))(commandBuffer, pipelineStage, dstBuffer, dstOffset, marker);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass) {
  std::lock_guard lk(g.mu);
  hit("vkCreateRenderPass2");
  ensure_b();
  VkResult r = ((PFN_vkCreateRenderPass2) gen_a(55))(device, pCreateInfo, pAllocator, pRenderPass);

  if (r == VK_SUCCESS && g.dev_b) {
    GenTx t;
    VkRenderPass bh = VK_NULL_HANDLE;
    auto *bi = t.arr(pCreateInfo, 1);
    auto f = (PFN_vkCreateRenderPass2) gen_b(55);
    if (t.ok && f && f(g.dev_b, bi, nullptr, &bh) == VK_SUCCESS) g.rps[K(*pRenderPass)] = K(bh);
    else miss("vkCreateRenderPass2");
  }
  return r;
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawIndirectCount(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride) {
  std::unique_lock lk(g.mu);
  hit("vkCmdDrawIndirectCount");
  Cb *c = cb_of(commandBuffer);
  split_prepare_read(lk, c, commandBuffer, VK_NULL_HANDLE);
  bool to_a = true, to_b = false;
  split_draw_flags(c, &to_a, &to_b);
  if (c) c->rp_draws++;
  if (to_b) {
    auto f = (PFN_vkCmdDrawIndirectCount) gen_b(56);
    GenTx t;
    auto v0 = t.h(buffer);
    auto v2 = t.h(countBuffer);
    if (t.skip) vs_gen_skip("vkCmdDrawIndirectCount");
    else if (t.ok && f) bq_call(f, c->b, v0, offset, v2, countBufferOffset, maxDrawCount, stride);
    else b_state_bad(c, "vkCmdDrawIndirectCount");
  }
  if (to_a) ((PFN_vkCmdDrawIndirectCount) gen_a(56))(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawIndexedIndirectCount(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride) {
  std::unique_lock lk(g.mu);
  hit("vkCmdDrawIndexedIndirectCount");
  Cb *c = cb_of(commandBuffer);
  split_prepare_read(lk, c, commandBuffer, VK_NULL_HANDLE);
  bool to_a = true, to_b = false;
  split_draw_flags(c, &to_a, &to_b);
  if (c) c->rp_draws++;
  if (to_b) {
    auto f = (PFN_vkCmdDrawIndexedIndirectCount) gen_b(57);
    GenTx t;
    auto v0 = t.h(buffer);
    auto v2 = t.h(countBuffer);
    if (t.skip) vs_gen_skip("vkCmdDrawIndexedIndirectCount");
    else if (t.ok && f) bq_call(f, c->b, v0, offset, v2, countBufferOffset, maxDrawCount, stride);
    else b_state_bad(c, "vkCmdDrawIndexedIndirectCount");
  }
  if (to_a) ((PFN_vkCmdDrawIndexedIndirectCount) gen_a(57))(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetCheckpointNV(VkCommandBuffer commandBuffer, const void* pCheckpointMarker) {
  hit("vkCmdSetCheckpointNV");
  ((PFN_vkCmdSetCheckpointNV) gen_a(58))(commandBuffer, pCheckpointMarker);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindTransformFeedbackBuffersEXT(VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount, const VkBuffer* pBuffers, const VkDeviceSize* pOffsets, const VkDeviceSize* pSizes) {
  hit("vkCmdBindTransformFeedbackBuffersEXT");
  split_disable("vkCmdBindTransformFeedbackBuffersEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindTransformFeedbackBuffersEXT) gen_a(59))(commandBuffer, firstBinding, bindingCount, pBuffers, pOffsets, pSizes);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBeginTransformFeedbackEXT(VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer, uint32_t counterBufferCount, const VkBuffer* pCounterBuffers, const VkDeviceSize* pCounterBufferOffsets) {
  hit("vkCmdBeginTransformFeedbackEXT");
  split_disable("vkCmdBeginTransformFeedbackEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBeginTransformFeedbackEXT) gen_a(60))(commandBuffer, firstCounterBuffer, counterBufferCount, pCounterBuffers, pCounterBufferOffsets);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdEndTransformFeedbackEXT(VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer, uint32_t counterBufferCount, const VkBuffer* pCounterBuffers, const VkDeviceSize* pCounterBufferOffsets) {
  hit("vkCmdEndTransformFeedbackEXT");
  split_disable("vkCmdEndTransformFeedbackEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdEndTransformFeedbackEXT) gen_a(61))(commandBuffer, firstCounterBuffer, counterBufferCount, pCounterBuffers, pCounterBufferOffsets);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBeginQueryIndexedEXT(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query, VkQueryControlFlags flags, uint32_t index) {
  hit("vkCmdBeginQueryIndexedEXT");
  split_disable("vkCmdBeginQueryIndexedEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBeginQueryIndexedEXT) gen_a(62))(commandBuffer, queryPool, query, flags, index);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdEndQueryIndexedEXT(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query, uint32_t index) {
  hit("vkCmdEndQueryIndexedEXT");
  split_disable("vkCmdEndQueryIndexedEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdEndQueryIndexedEXT) gen_a(63))(commandBuffer, queryPool, query, index);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawIndirectByteCountEXT(VkCommandBuffer commandBuffer, uint32_t instanceCount, uint32_t firstInstance, VkBuffer counterBuffer, VkDeviceSize counterBufferOffset, uint32_t counterOffset, uint32_t vertexStride) {
  hit("vkCmdDrawIndirectByteCountEXT");
  split_disable("vkCmdDrawIndirectByteCountEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawIndirectByteCountEXT) gen_a(64))(commandBuffer, instanceCount, firstInstance, counterBuffer, counterBufferOffset, counterOffset, vertexStride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetExclusiveScissorNV(VkCommandBuffer commandBuffer, uint32_t firstExclusiveScissor, uint32_t exclusiveScissorCount, const VkRect2D* pExclusiveScissors) {
  hit("vkCmdSetExclusiveScissorNV");
  split_disable("vkCmdSetExclusiveScissorNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetExclusiveScissorNV) gen_a(65))(commandBuffer, firstExclusiveScissor, exclusiveScissorCount, pExclusiveScissors);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetExclusiveScissorEnableNV(VkCommandBuffer commandBuffer, uint32_t firstExclusiveScissor, uint32_t exclusiveScissorCount, const VkBool32* pExclusiveScissorEnables) {
  hit("vkCmdSetExclusiveScissorEnableNV");
  split_disable("vkCmdSetExclusiveScissorEnableNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetExclusiveScissorEnableNV) gen_a(66))(commandBuffer, firstExclusiveScissor, exclusiveScissorCount, pExclusiveScissorEnables);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindShadingRateImageNV(VkCommandBuffer commandBuffer, VkImageView imageView, VkImageLayout imageLayout) {
  hit("vkCmdBindShadingRateImageNV");
  split_disable("vkCmdBindShadingRateImageNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindShadingRateImageNV) gen_a(67))(commandBuffer, imageView, imageLayout);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetViewportShadingRatePaletteNV(VkCommandBuffer commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const VkShadingRatePaletteNV* pShadingRatePalettes) {
  hit("vkCmdSetViewportShadingRatePaletteNV");
  split_disable("vkCmdSetViewportShadingRatePaletteNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetViewportShadingRatePaletteNV) gen_a(68))(commandBuffer, firstViewport, viewportCount, pShadingRatePalettes);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetCoarseSampleOrderNV(VkCommandBuffer commandBuffer, VkCoarseSampleOrderTypeNV sampleOrderType, uint32_t customSampleOrderCount, const VkCoarseSampleOrderCustomNV* pCustomSampleOrders) {
  hit("vkCmdSetCoarseSampleOrderNV");
  split_disable("vkCmdSetCoarseSampleOrderNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetCoarseSampleOrderNV) gen_a(69))(commandBuffer, sampleOrderType, customSampleOrderCount, pCustomSampleOrders);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawMeshTasksNV(VkCommandBuffer commandBuffer, uint32_t taskCount, uint32_t firstTask) {
  hit("vkCmdDrawMeshTasksNV");
  split_disable("vkCmdDrawMeshTasksNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawMeshTasksNV) gen_a(70))(commandBuffer, taskCount, firstTask);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawMeshTasksIndirectNV(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride) {
  hit("vkCmdDrawMeshTasksIndirectNV");
  split_disable("vkCmdDrawMeshTasksIndirectNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawMeshTasksIndirectNV) gen_a(71))(commandBuffer, buffer, offset, drawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawMeshTasksIndirectCountNV(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride) {
  hit("vkCmdDrawMeshTasksIndirectCountNV");
  split_disable("vkCmdDrawMeshTasksIndirectCountNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawMeshTasksIndirectCountNV) gen_a(72))(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawMeshTasksEXT(VkCommandBuffer commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) {
  hit("vkCmdDrawMeshTasksEXT");
  split_disable("vkCmdDrawMeshTasksEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawMeshTasksEXT) gen_a(73))(commandBuffer, groupCountX, groupCountY, groupCountZ);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawMeshTasksIndirectEXT(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride) {
  hit("vkCmdDrawMeshTasksIndirectEXT");
  split_disable("vkCmdDrawMeshTasksIndirectEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawMeshTasksIndirectEXT) gen_a(74))(commandBuffer, buffer, offset, drawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawMeshTasksIndirectCountEXT(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride) {
  hit("vkCmdDrawMeshTasksIndirectCountEXT");
  split_disable("vkCmdDrawMeshTasksIndirectCountEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawMeshTasksIndirectCountEXT) gen_a(75))(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindInvocationMaskHUAWEI(VkCommandBuffer commandBuffer, VkImageView imageView, VkImageLayout imageLayout) {
  hit("vkCmdBindInvocationMaskHUAWEI");
  split_disable("vkCmdBindInvocationMaskHUAWEI");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindInvocationMaskHUAWEI) gen_a(76))(commandBuffer, imageView, imageLayout);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyAccelerationStructureNV(VkCommandBuffer commandBuffer, VkAccelerationStructureNV dst, VkAccelerationStructureNV src, VkCopyAccelerationStructureModeKHR mode) {
  hit("vkCmdCopyAccelerationStructureNV");
  split_disable("vkCmdCopyAccelerationStructureNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyAccelerationStructureNV) gen_a(77))(commandBuffer, dst, src, mode);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyAccelerationStructureKHR(VkCommandBuffer commandBuffer, const VkCopyAccelerationStructureInfoKHR* pInfo) {
  hit("vkCmdCopyAccelerationStructureKHR");
  split_disable("vkCmdCopyAccelerationStructureKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyAccelerationStructureKHR) gen_a(78))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyAccelerationStructureToMemoryKHR(VkCommandBuffer commandBuffer, const VkCopyAccelerationStructureToMemoryInfoKHR* pInfo) {
  hit("vkCmdCopyAccelerationStructureToMemoryKHR");
  split_disable("vkCmdCopyAccelerationStructureToMemoryKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyAccelerationStructureToMemoryKHR) gen_a(79))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyMemoryToAccelerationStructureKHR(VkCommandBuffer commandBuffer, const VkCopyMemoryToAccelerationStructureInfoKHR* pInfo) {
  hit("vkCmdCopyMemoryToAccelerationStructureKHR");
  split_disable("vkCmdCopyMemoryToAccelerationStructureKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyMemoryToAccelerationStructureKHR) gen_a(80))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdWriteAccelerationStructuresPropertiesKHR(VkCommandBuffer commandBuffer, uint32_t accelerationStructureCount, const VkAccelerationStructureKHR* pAccelerationStructures, VkQueryType queryType, VkQueryPool queryPool, uint32_t firstQuery) {
  hit("vkCmdWriteAccelerationStructuresPropertiesKHR");
  split_disable("vkCmdWriteAccelerationStructuresPropertiesKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdWriteAccelerationStructuresPropertiesKHR) gen_a(81))(commandBuffer, accelerationStructureCount, pAccelerationStructures, queryType, queryPool, firstQuery);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdWriteAccelerationStructuresPropertiesNV(VkCommandBuffer commandBuffer, uint32_t accelerationStructureCount, const VkAccelerationStructureNV* pAccelerationStructures, VkQueryType queryType, VkQueryPool queryPool, uint32_t firstQuery) {
  hit("vkCmdWriteAccelerationStructuresPropertiesNV");
  split_disable("vkCmdWriteAccelerationStructuresPropertiesNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdWriteAccelerationStructuresPropertiesNV) gen_a(82))(commandBuffer, accelerationStructureCount, pAccelerationStructures, queryType, queryPool, firstQuery);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBuildAccelerationStructureNV(VkCommandBuffer commandBuffer, const VkAccelerationStructureInfoNV* pInfo, VkBuffer instanceData, VkDeviceSize instanceOffset, VkBool32 update, VkAccelerationStructureNV dst, VkAccelerationStructureNV src, VkBuffer scratch, VkDeviceSize scratchOffset) {
  hit("vkCmdBuildAccelerationStructureNV");
  split_disable("vkCmdBuildAccelerationStructureNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBuildAccelerationStructureNV) gen_a(83))(commandBuffer, pInfo, instanceData, instanceOffset, update, dst, src, scratch, scratchOffset);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdTraceRaysKHR(VkCommandBuffer commandBuffer, const VkStridedDeviceAddressRegionKHR* pRaygenShaderBindingTable, const VkStridedDeviceAddressRegionKHR* pMissShaderBindingTable, const VkStridedDeviceAddressRegionKHR* pHitShaderBindingTable, const VkStridedDeviceAddressRegionKHR* pCallableShaderBindingTable, uint32_t width, uint32_t height, uint32_t depth) {
  hit("vkCmdTraceRaysKHR");
  split_disable("vkCmdTraceRaysKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdTraceRaysKHR) gen_a(84))(commandBuffer, pRaygenShaderBindingTable, pMissShaderBindingTable, pHitShaderBindingTable, pCallableShaderBindingTable, width, height, depth);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdTraceRaysNV(VkCommandBuffer commandBuffer, VkBuffer raygenShaderBindingTableBuffer, VkDeviceSize raygenShaderBindingOffset, VkBuffer missShaderBindingTableBuffer, VkDeviceSize missShaderBindingOffset, VkDeviceSize missShaderBindingStride, VkBuffer hitShaderBindingTableBuffer, VkDeviceSize hitShaderBindingOffset, VkDeviceSize hitShaderBindingStride, VkBuffer callableShaderBindingTableBuffer, VkDeviceSize callableShaderBindingOffset, VkDeviceSize callableShaderBindingStride, uint32_t width, uint32_t height, uint32_t depth) {
  hit("vkCmdTraceRaysNV");
  split_disable("vkCmdTraceRaysNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdTraceRaysNV) gen_a(85))(commandBuffer, raygenShaderBindingTableBuffer, raygenShaderBindingOffset, missShaderBindingTableBuffer, missShaderBindingOffset, missShaderBindingStride, hitShaderBindingTableBuffer, hitShaderBindingOffset, hitShaderBindingStride, callableShaderBindingTableBuffer, callableShaderBindingOffset, callableShaderBindingStride, width, height, depth);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdTraceRaysIndirectKHR(VkCommandBuffer commandBuffer, const VkStridedDeviceAddressRegionKHR* pRaygenShaderBindingTable, const VkStridedDeviceAddressRegionKHR* pMissShaderBindingTable, const VkStridedDeviceAddressRegionKHR* pHitShaderBindingTable, const VkStridedDeviceAddressRegionKHR* pCallableShaderBindingTable, VkDeviceAddress indirectDeviceAddress) {
  hit("vkCmdTraceRaysIndirectKHR");
  split_disable("vkCmdTraceRaysIndirectKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdTraceRaysIndirectKHR) gen_a(86))(commandBuffer, pRaygenShaderBindingTable, pMissShaderBindingTable, pHitShaderBindingTable, pCallableShaderBindingTable, indirectDeviceAddress);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdTraceRaysIndirect2KHR(VkCommandBuffer commandBuffer, VkDeviceAddress indirectDeviceAddress) {
  hit("vkCmdTraceRaysIndirect2KHR");
  split_disable("vkCmdTraceRaysIndirect2KHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdTraceRaysIndirect2KHR) gen_a(87))(commandBuffer, indirectDeviceAddress);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBuildClusterAccelerationStructureIndirectNV(VkCommandBuffer commandBuffer, const VkClusterAccelerationStructureCommandsInfoNV* pCommandInfos) {
  hit("vkCmdBuildClusterAccelerationStructureIndirectNV");
  split_disable("vkCmdBuildClusterAccelerationStructureIndirectNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBuildClusterAccelerationStructureIndirectNV) gen_a(88))(commandBuffer, pCommandInfos);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetRayTracingPipelineStackSizeKHR(VkCommandBuffer commandBuffer, uint32_t pipelineStackSize) {
  hit("vkCmdSetRayTracingPipelineStackSizeKHR");
  split_disable("vkCmdSetRayTracingPipelineStackSizeKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetRayTracingPipelineStackSizeKHR) gen_a(89))(commandBuffer, pipelineStackSize);
}

VKAPI_ATTR uint32_t VKAPI_CALL gx_GetImageViewHandleNVX(VkDevice device, const VkImageViewHandleInfoNVX* pInfo) {
  hit("vkGetImageViewHandleNVX");
  split_disable("vkGetImageViewHandleNVX");
  return ((PFN_vkGetImageViewHandleNVX) gen_a(90))(device, pInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_GetImageViewAddressNVX(VkDevice device, VkImageView imageView, VkImageViewAddressPropertiesNVX* pProperties) {
  hit("vkGetImageViewAddressNVX");
  split_disable("vkGetImageViewAddressNVX");
  return ((PFN_vkGetImageViewAddressNVX) gen_a(91))(device, imageView, pProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CmdSetPerformanceMarkerINTEL(VkCommandBuffer commandBuffer, const VkPerformanceMarkerInfoINTEL* pMarkerInfo) {
  hit("vkCmdSetPerformanceMarkerINTEL");
  split_disable("vkCmdSetPerformanceMarkerINTEL");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  return ((PFN_vkCmdSetPerformanceMarkerINTEL) gen_a(92))(commandBuffer, pMarkerInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CmdSetPerformanceStreamMarkerINTEL(VkCommandBuffer commandBuffer, const VkPerformanceStreamMarkerInfoINTEL* pMarkerInfo) {
  hit("vkCmdSetPerformanceStreamMarkerINTEL");
  split_disable("vkCmdSetPerformanceStreamMarkerINTEL");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  return ((PFN_vkCmdSetPerformanceStreamMarkerINTEL) gen_a(93))(commandBuffer, pMarkerInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CmdSetPerformanceOverrideINTEL(VkCommandBuffer commandBuffer, const VkPerformanceOverrideInfoINTEL* pOverrideInfo) {
  hit("vkCmdSetPerformanceOverrideINTEL");
  split_disable("vkCmdSetPerformanceOverrideINTEL");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  return ((PFN_vkCmdSetPerformanceOverrideINTEL) gen_a(94))(commandBuffer, pOverrideInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetLineStipple(VkCommandBuffer commandBuffer, uint32_t lineStippleFactor, uint16_t lineStipplePattern) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetLineStipple");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetLineStipple) gen_b(95);
    if (f) bq_call(f, c->b, lineStippleFactor, lineStipplePattern);
    else b_state_bad(c, "vkCmdSetLineStipple");
  }
  ((PFN_vkCmdSetLineStipple) gen_a(95))(commandBuffer, lineStippleFactor, lineStipplePattern);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBuildAccelerationStructuresKHR(VkCommandBuffer commandBuffer, uint32_t infoCount, const VkAccelerationStructureBuildGeometryInfoKHR* pInfos, const VkAccelerationStructureBuildRangeInfoKHR* const* ppBuildRangeInfos) {
  hit("vkCmdBuildAccelerationStructuresKHR");
  split_disable("vkCmdBuildAccelerationStructuresKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBuildAccelerationStructuresKHR) gen_a(96))(commandBuffer, infoCount, pInfos, ppBuildRangeInfos);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBuildAccelerationStructuresIndirectKHR(VkCommandBuffer commandBuffer, uint32_t infoCount, const VkAccelerationStructureBuildGeometryInfoKHR* pInfos, const VkDeviceAddress* pIndirectDeviceAddresses, const uint32_t* pIndirectStrides, const uint32_t* const* ppMaxPrimitiveCounts) {
  hit("vkCmdBuildAccelerationStructuresIndirectKHR");
  split_disable("vkCmdBuildAccelerationStructuresIndirectKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBuildAccelerationStructuresIndirectKHR) gen_a(97))(commandBuffer, infoCount, pInfos, pIndirectDeviceAddresses, pIndirectStrides, ppMaxPrimitiveCounts);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindIndexBuffer2(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VkIndexType indexType) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdBindIndexBuffer2");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdBindIndexBuffer2) gen_b(98);
    GenTx t;
    auto v0 = t.h(buffer);
    if (t.skip) vs_gen_skip("vkCmdBindIndexBuffer2");
    else if (t.ok && f) bq_call(f, c->b, v0, offset, size, indexType);
    else b_state_bad(c, "vkCmdBindIndexBuffer2");
  }
  ((PFN_vkCmdBindIndexBuffer2) gen_a(98))(commandBuffer, buffer, offset, size, indexType);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindVertexBuffers2(VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount, const VkBuffer* pBuffers, const VkDeviceSize* pOffsets, const VkDeviceSize* pSizes, const VkDeviceSize* pStrides) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdBindVertexBuffers2");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdBindVertexBuffers2) gen_b(99);
    GenTx t;
    auto v2 = t.arr(pBuffers, bindingCount);
    if (t.skip) vs_gen_skip("vkCmdBindVertexBuffers2");
    else if (t.ok && f) bq_vb2(f, c->b, firstBinding, bindingCount, v2, pOffsets, pSizes, pStrides);
    else b_state_bad(c, "vkCmdBindVertexBuffers2");
  }
  ((PFN_vkCmdBindVertexBuffers2) gen_a(99))(commandBuffer, firstBinding, bindingCount, pBuffers, pOffsets, pSizes, pStrides);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDepthBoundsTestEnable(VkCommandBuffer commandBuffer, VkBool32 depthBoundsTestEnable) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetDepthBoundsTestEnable");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetDepthBoundsTestEnable) gen_b(100);
    if (f) bq_call(f, c->b, depthBoundsTestEnable);
    else b_state_bad(c, "vkCmdSetDepthBoundsTestEnable");
  }
  ((PFN_vkCmdSetDepthBoundsTestEnable) gen_a(100))(commandBuffer, depthBoundsTestEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetPatchControlPointsEXT(VkCommandBuffer commandBuffer, uint32_t patchControlPoints) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetPatchControlPointsEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetPatchControlPointsEXT) gen_b(101);
    if (f) bq_call(f, c->b, patchControlPoints);
    else b_state_bad(c, "vkCmdSetPatchControlPointsEXT");
  }
  ((PFN_vkCmdSetPatchControlPointsEXT) gen_a(101))(commandBuffer, patchControlPoints);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetLogicOpEXT(VkCommandBuffer commandBuffer, VkLogicOp logicOp) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetLogicOpEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetLogicOpEXT) gen_b(102);
    if (f) bq_call(f, c->b, logicOp);
    else b_state_bad(c, "vkCmdSetLogicOpEXT");
  }
  ((PFN_vkCmdSetLogicOpEXT) gen_a(102))(commandBuffer, logicOp);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetTessellationDomainOriginEXT(VkCommandBuffer commandBuffer, VkTessellationDomainOrigin domainOrigin) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetTessellationDomainOriginEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetTessellationDomainOriginEXT) gen_b(103);
    if (f) bq_call(f, c->b, domainOrigin);
    else b_state_bad(c, "vkCmdSetTessellationDomainOriginEXT");
  }
  ((PFN_vkCmdSetTessellationDomainOriginEXT) gen_a(103))(commandBuffer, domainOrigin);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDepthClampEnableEXT(VkCommandBuffer commandBuffer, VkBool32 depthClampEnable) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetDepthClampEnableEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetDepthClampEnableEXT) gen_b(104);
    if (f) bq_call(f, c->b, depthClampEnable);
    else b_state_bad(c, "vkCmdSetDepthClampEnableEXT");
  }
  ((PFN_vkCmdSetDepthClampEnableEXT) gen_a(104))(commandBuffer, depthClampEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetPolygonModeEXT(VkCommandBuffer commandBuffer, VkPolygonMode polygonMode) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetPolygonModeEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetPolygonModeEXT) gen_b(105);
    if (f) bq_call(f, c->b, polygonMode);
    else b_state_bad(c, "vkCmdSetPolygonModeEXT");
  }
  ((PFN_vkCmdSetPolygonModeEXT) gen_a(105))(commandBuffer, polygonMode);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetRasterizationSamplesEXT(VkCommandBuffer commandBuffer, VkSampleCountFlagBits rasterizationSamples) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetRasterizationSamplesEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetRasterizationSamplesEXT) gen_b(106);
    if (f) bq_call(f, c->b, rasterizationSamples);
    else b_state_bad(c, "vkCmdSetRasterizationSamplesEXT");
  }
  ((PFN_vkCmdSetRasterizationSamplesEXT) gen_a(106))(commandBuffer, rasterizationSamples);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetSampleMaskEXT(VkCommandBuffer commandBuffer, VkSampleCountFlagBits samples, const VkSampleMask* pSampleMask) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetSampleMaskEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetSampleMaskEXT) gen_b(107);
    if (f) bq_drain(), f(c->b, samples, pSampleMask);
    else b_state_bad(c, "vkCmdSetSampleMaskEXT");
  }
  ((PFN_vkCmdSetSampleMaskEXT) gen_a(107))(commandBuffer, samples, pSampleMask);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetAlphaToCoverageEnableEXT(VkCommandBuffer commandBuffer, VkBool32 alphaToCoverageEnable) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetAlphaToCoverageEnableEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetAlphaToCoverageEnableEXT) gen_b(108);
    if (f) bq_call(f, c->b, alphaToCoverageEnable);
    else b_state_bad(c, "vkCmdSetAlphaToCoverageEnableEXT");
  }
  ((PFN_vkCmdSetAlphaToCoverageEnableEXT) gen_a(108))(commandBuffer, alphaToCoverageEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetAlphaToOneEnableEXT(VkCommandBuffer commandBuffer, VkBool32 alphaToOneEnable) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetAlphaToOneEnableEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetAlphaToOneEnableEXT) gen_b(109);
    if (f) bq_call(f, c->b, alphaToOneEnable);
    else b_state_bad(c, "vkCmdSetAlphaToOneEnableEXT");
  }
  ((PFN_vkCmdSetAlphaToOneEnableEXT) gen_a(109))(commandBuffer, alphaToOneEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetLogicOpEnableEXT(VkCommandBuffer commandBuffer, VkBool32 logicOpEnable) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetLogicOpEnableEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetLogicOpEnableEXT) gen_b(110);
    if (f) bq_call(f, c->b, logicOpEnable);
    else b_state_bad(c, "vkCmdSetLogicOpEnableEXT");
  }
  ((PFN_vkCmdSetLogicOpEnableEXT) gen_a(110))(commandBuffer, logicOpEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetRasterizationStreamEXT(VkCommandBuffer commandBuffer, uint32_t rasterizationStream) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetRasterizationStreamEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetRasterizationStreamEXT) gen_b(111);
    if (f) bq_call(f, c->b, rasterizationStream);
    else b_state_bad(c, "vkCmdSetRasterizationStreamEXT");
  }
  ((PFN_vkCmdSetRasterizationStreamEXT) gen_a(111))(commandBuffer, rasterizationStream);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetConservativeRasterizationModeEXT(VkCommandBuffer commandBuffer, VkConservativeRasterizationModeEXT conservativeRasterizationMode) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetConservativeRasterizationModeEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetConservativeRasterizationModeEXT) gen_b(112);
    if (f) bq_call(f, c->b, conservativeRasterizationMode);
    else b_state_bad(c, "vkCmdSetConservativeRasterizationModeEXT");
  }
  ((PFN_vkCmdSetConservativeRasterizationModeEXT) gen_a(112))(commandBuffer, conservativeRasterizationMode);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetExtraPrimitiveOverestimationSizeEXT(VkCommandBuffer commandBuffer, float extraPrimitiveOverestimationSize) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetExtraPrimitiveOverestimationSizeEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetExtraPrimitiveOverestimationSizeEXT) gen_b(113);
    if (f) bq_call(f, c->b, extraPrimitiveOverestimationSize);
    else b_state_bad(c, "vkCmdSetExtraPrimitiveOverestimationSizeEXT");
  }
  ((PFN_vkCmdSetExtraPrimitiveOverestimationSizeEXT) gen_a(113))(commandBuffer, extraPrimitiveOverestimationSize);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDepthClipEnableEXT(VkCommandBuffer commandBuffer, VkBool32 depthClipEnable) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetDepthClipEnableEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetDepthClipEnableEXT) gen_b(114);
    if (f) bq_call(f, c->b, depthClipEnable);
    else b_state_bad(c, "vkCmdSetDepthClipEnableEXT");
  }
  ((PFN_vkCmdSetDepthClipEnableEXT) gen_a(114))(commandBuffer, depthClipEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetSampleLocationsEnableEXT(VkCommandBuffer commandBuffer, VkBool32 sampleLocationsEnable) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetSampleLocationsEnableEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetSampleLocationsEnableEXT) gen_b(115);
    if (f) bq_call(f, c->b, sampleLocationsEnable);
    else b_state_bad(c, "vkCmdSetSampleLocationsEnableEXT");
  }
  ((PFN_vkCmdSetSampleLocationsEnableEXT) gen_a(115))(commandBuffer, sampleLocationsEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetColorBlendAdvancedEXT(VkCommandBuffer commandBuffer, uint32_t firstAttachment, uint32_t attachmentCount, const VkColorBlendAdvancedEXT* pColorBlendAdvanced) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetColorBlendAdvancedEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetColorBlendAdvancedEXT) gen_b(116);
    if (f) bq_drain(), f(c->b, firstAttachment, attachmentCount, pColorBlendAdvanced);
    else b_state_bad(c, "vkCmdSetColorBlendAdvancedEXT");
  }
  ((PFN_vkCmdSetColorBlendAdvancedEXT) gen_a(116))(commandBuffer, firstAttachment, attachmentCount, pColorBlendAdvanced);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetProvokingVertexModeEXT(VkCommandBuffer commandBuffer, VkProvokingVertexModeEXT provokingVertexMode) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetProvokingVertexModeEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetProvokingVertexModeEXT) gen_b(117);
    if (f) bq_call(f, c->b, provokingVertexMode);
    else b_state_bad(c, "vkCmdSetProvokingVertexModeEXT");
  }
  ((PFN_vkCmdSetProvokingVertexModeEXT) gen_a(117))(commandBuffer, provokingVertexMode);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetLineRasterizationModeEXT(VkCommandBuffer commandBuffer, VkLineRasterizationModeEXT lineRasterizationMode) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetLineRasterizationModeEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetLineRasterizationModeEXT) gen_b(118);
    if (f) bq_call(f, c->b, lineRasterizationMode);
    else b_state_bad(c, "vkCmdSetLineRasterizationModeEXT");
  }
  ((PFN_vkCmdSetLineRasterizationModeEXT) gen_a(118))(commandBuffer, lineRasterizationMode);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetLineStippleEnableEXT(VkCommandBuffer commandBuffer, VkBool32 stippledLineEnable) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetLineStippleEnableEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetLineStippleEnableEXT) gen_b(119);
    if (f) bq_call(f, c->b, stippledLineEnable);
    else b_state_bad(c, "vkCmdSetLineStippleEnableEXT");
  }
  ((PFN_vkCmdSetLineStippleEnableEXT) gen_a(119))(commandBuffer, stippledLineEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDepthClipNegativeOneToOneEXT(VkCommandBuffer commandBuffer, VkBool32 negativeOneToOne) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetDepthClipNegativeOneToOneEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetDepthClipNegativeOneToOneEXT) gen_b(120);
    if (f) bq_call(f, c->b, negativeOneToOne);
    else b_state_bad(c, "vkCmdSetDepthClipNegativeOneToOneEXT");
  }
  ((PFN_vkCmdSetDepthClipNegativeOneToOneEXT) gen_a(120))(commandBuffer, negativeOneToOne);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetViewportWScalingEnableNV(VkCommandBuffer commandBuffer, VkBool32 viewportWScalingEnable) {
  hit("vkCmdSetViewportWScalingEnableNV");
  split_disable("vkCmdSetViewportWScalingEnableNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetViewportWScalingEnableNV) gen_a(121))(commandBuffer, viewportWScalingEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetViewportSwizzleNV(VkCommandBuffer commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const VkViewportSwizzleNV* pViewportSwizzles) {
  hit("vkCmdSetViewportSwizzleNV");
  split_disable("vkCmdSetViewportSwizzleNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetViewportSwizzleNV) gen_a(122))(commandBuffer, firstViewport, viewportCount, pViewportSwizzles);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetCoverageToColorEnableNV(VkCommandBuffer commandBuffer, VkBool32 coverageToColorEnable) {
  hit("vkCmdSetCoverageToColorEnableNV");
  split_disable("vkCmdSetCoverageToColorEnableNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetCoverageToColorEnableNV) gen_a(123))(commandBuffer, coverageToColorEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetCoverageToColorLocationNV(VkCommandBuffer commandBuffer, uint32_t coverageToColorLocation) {
  hit("vkCmdSetCoverageToColorLocationNV");
  split_disable("vkCmdSetCoverageToColorLocationNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetCoverageToColorLocationNV) gen_a(124))(commandBuffer, coverageToColorLocation);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetCoverageModulationModeNV(VkCommandBuffer commandBuffer, VkCoverageModulationModeNV coverageModulationMode) {
  hit("vkCmdSetCoverageModulationModeNV");
  split_disable("vkCmdSetCoverageModulationModeNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetCoverageModulationModeNV) gen_a(125))(commandBuffer, coverageModulationMode);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetCoverageModulationTableEnableNV(VkCommandBuffer commandBuffer, VkBool32 coverageModulationTableEnable) {
  hit("vkCmdSetCoverageModulationTableEnableNV");
  split_disable("vkCmdSetCoverageModulationTableEnableNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetCoverageModulationTableEnableNV) gen_a(126))(commandBuffer, coverageModulationTableEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetCoverageModulationTableNV(VkCommandBuffer commandBuffer, uint32_t coverageModulationTableCount, const float* pCoverageModulationTable) {
  hit("vkCmdSetCoverageModulationTableNV");
  split_disable("vkCmdSetCoverageModulationTableNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetCoverageModulationTableNV) gen_a(127))(commandBuffer, coverageModulationTableCount, pCoverageModulationTable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetShadingRateImageEnableNV(VkCommandBuffer commandBuffer, VkBool32 shadingRateImageEnable) {
  hit("vkCmdSetShadingRateImageEnableNV");
  split_disable("vkCmdSetShadingRateImageEnableNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetShadingRateImageEnableNV) gen_a(128))(commandBuffer, shadingRateImageEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetCoverageReductionModeNV(VkCommandBuffer commandBuffer, VkCoverageReductionModeNV coverageReductionMode) {
  hit("vkCmdSetCoverageReductionModeNV");
  split_disable("vkCmdSetCoverageReductionModeNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetCoverageReductionModeNV) gen_a(129))(commandBuffer, coverageReductionMode);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetRepresentativeFragmentTestEnableNV(VkCommandBuffer commandBuffer, VkBool32 representativeFragmentTestEnable) {
  hit("vkCmdSetRepresentativeFragmentTestEnableNV");
  split_disable("vkCmdSetRepresentativeFragmentTestEnableNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetRepresentativeFragmentTestEnableNV) gen_a(130))(commandBuffer, representativeFragmentTestEnable);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdResolveImage2(VkCommandBuffer commandBuffer, const VkResolveImageInfo2* pResolveImageInfo) {
  std::lock_guard lk(g.mu);
  hit("vkCmdResolveImage2");
  Cb *c = cb_of(commandBuffer);
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdResolveImage2) gen_b(131);
    GenTx t;
    auto v0 = t.arr(pResolveImageInfo, 1);
    if (t.skip) vs_gen_skip("vkCmdResolveImage2");
    else if (t.ok && f) bq_drain(), f(c->b, v0);
    else b_state_bad(c, "vkCmdResolveImage2");
  }
  ((PFN_vkCmdResolveImage2) gen_a(131))(commandBuffer, pResolveImageInfo);
  for (uint32_t i = 0; i < pResolveImageInfo->regionCount; i++) {
    const VkImageResolve2 &r = pResolveImageInfo->pRegions[i];
    img_note_copy_ext(pResolveImageInfo->srcImage, pResolveImageInfo->dstImage, r.srcSubresource, r.dstSubresource, r.srcOffset, r.dstOffset, r.extent);
  }
  s1_note_present_src(pResolveImageInfo->srcImage, pResolveImageInfo->dstImage);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetFragmentShadingRateKHR(VkCommandBuffer commandBuffer, const VkExtent2D* pFragmentSize, const VkFragmentShadingRateCombinerOpKHR combinerOps[2]) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetFragmentShadingRateKHR");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetFragmentShadingRateKHR) gen_b(132);
    if (f) bq_drain(), f(c->b, pFragmentSize, combinerOps);
    else b_state_bad(c, "vkCmdSetFragmentShadingRateKHR");
  }
  ((PFN_vkCmdSetFragmentShadingRateKHR) gen_a(132))(commandBuffer, pFragmentSize, combinerOps);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetFragmentShadingRateEnumNV(VkCommandBuffer commandBuffer, VkFragmentShadingRateNV shadingRate, const VkFragmentShadingRateCombinerOpKHR combinerOps[2]) {
  hit("vkCmdSetFragmentShadingRateEnumNV");
  split_disable("vkCmdSetFragmentShadingRateEnumNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetFragmentShadingRateEnumNV) gen_a(133))(commandBuffer, shadingRate, combinerOps);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetVertexInputEXT(VkCommandBuffer commandBuffer, uint32_t vertexBindingDescriptionCount, const VkVertexInputBindingDescription2EXT* pVertexBindingDescriptions, uint32_t vertexAttributeDescriptionCount, const VkVertexInputAttributeDescription2EXT* pVertexAttributeDescriptions) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdSetVertexInputEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetVertexInputEXT) gen_b(134);
    GenTx t;
    auto v1 = t.arr(pVertexBindingDescriptions, vertexBindingDescriptionCount);
    auto v3 = t.arr(pVertexAttributeDescriptions, vertexAttributeDescriptionCount);
    if (t.skip) vs_gen_skip("vkCmdSetVertexInputEXT");
    else if (t.ok && f) bq_drain(), f(c->b, vertexBindingDescriptionCount, v1, vertexAttributeDescriptionCount, v3);
    else b_state_bad(c, "vkCmdSetVertexInputEXT");
  }
  ((PFN_vkCmdSetVertexInputEXT) gen_a(134))(commandBuffer, vertexBindingDescriptionCount, pVertexBindingDescriptions, vertexAttributeDescriptionCount, pVertexAttributeDescriptions);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetColorWriteEnableEXT(VkCommandBuffer commandBuffer, uint32_t attachmentCount, const VkBool32* pColorWriteEnables) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetColorWriteEnableEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetColorWriteEnableEXT) gen_b(135);
    if (f) bq_drain(), f(c->b, attachmentCount, pColorWriteEnables);
    else b_state_bad(c, "vkCmdSetColorWriteEnableEXT");
  }
  ((PFN_vkCmdSetColorWriteEnableEXT) gen_a(135))(commandBuffer, attachmentCount, pColorWriteEnables);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetEvent2(VkCommandBuffer commandBuffer, VkEvent event, const VkDependencyInfo* pDependencyInfo) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdSetEvent2");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetEvent2) gen_b(136);
    GenTx t;
    auto v0 = t.h(event);
    auto v1 = t.arr(pDependencyInfo, 1);
    if (t.skip) vs_gen_skip("vkCmdSetEvent2");
    else if (t.ok && f) bq_drain(), f(c->b, v0, v1);
    else b_state_bad(c, "vkCmdSetEvent2");
  }
  ((PFN_vkCmdSetEvent2) gen_a(136))(commandBuffer, event, pDependencyInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdResetEvent2(VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags2 stageMask) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdResetEvent2");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdResetEvent2) gen_b(137);
    GenTx t;
    auto v0 = t.h(event);
    if (t.skip) vs_gen_skip("vkCmdResetEvent2");
    else if (t.ok && f) bq_call(f, c->b, v0, stageMask);
    else b_state_bad(c, "vkCmdResetEvent2");
  }
  ((PFN_vkCmdResetEvent2) gen_a(137))(commandBuffer, event, stageMask);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdWaitEvents2(VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent* pEvents, const VkDependencyInfo* pDependencyInfos) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdWaitEvents2");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdWaitEvents2) gen_b(138);
    GenTx t;
    auto v1 = t.arr(pEvents, eventCount);
    auto v2 = t.arr(pDependencyInfos, eventCount);
    if (t.skip) vs_gen_skip("vkCmdWaitEvents2");
    else if (t.ok && f) bq_drain(), f(c->b, eventCount, v1, v2);
    else b_state_bad(c, "vkCmdWaitEvents2");
  }
  ((PFN_vkCmdWaitEvents2) gen_a(138))(commandBuffer, eventCount, pEvents, pDependencyInfos);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdWriteTimestamp2(VkCommandBuffer commandBuffer, VkPipelineStageFlags2 stage, VkQueryPool queryPool, uint32_t query) {
  hit("vkCmdWriteTimestamp2");
  ((PFN_vkCmdWriteTimestamp2) gen_a(139))(commandBuffer, stage, queryPool, query);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdWriteBufferMarker2AMD(VkCommandBuffer commandBuffer, VkPipelineStageFlags2 stage, VkBuffer dstBuffer, VkDeviceSize dstOffset, uint32_t marker) {
  hit("vkCmdWriteBufferMarker2AMD");
  ((PFN_vkCmdWriteBufferMarker2AMD) gen_a(140))(commandBuffer, stage, dstBuffer, dstOffset, marker);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CopyMemoryToImage(VkDevice device, const VkCopyMemoryToImageInfo* pCopyMemoryToImageInfo) {
  hit("vkCopyMemoryToImage");
  split_disable("vkCopyMemoryToImage");
  return ((PFN_vkCopyMemoryToImage) gen_a(141))(device, pCopyMemoryToImageInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CopyImageToMemory(VkDevice device, const VkCopyImageToMemoryInfo* pCopyImageToMemoryInfo) {
  hit("vkCopyImageToMemory");
  split_disable("vkCopyImageToMemory");
  return ((PFN_vkCopyImageToMemory) gen_a(142))(device, pCopyImageToMemoryInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CopyImageToImage(VkDevice device, const VkCopyImageToImageInfo* pCopyImageToImageInfo) {
  hit("vkCopyImageToImage");
  split_disable("vkCopyImageToImage");
  return ((PFN_vkCopyImageToImage) gen_a(143))(device, pCopyImageToImageInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_TransitionImageLayout(VkDevice device, uint32_t transitionCount, const VkHostImageLayoutTransitionInfo* pTransitions) {
  hit("vkTransitionImageLayout");
  split_disable("vkTransitionImageLayout");
  return ((PFN_vkTransitionImageLayout) gen_a(144))(device, transitionCount, pTransitions);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDecodeVideoKHR(VkCommandBuffer commandBuffer, const VkVideoDecodeInfoKHR* pDecodeInfo) {
  hit("vkCmdDecodeVideoKHR");
  split_disable("vkCmdDecodeVideoKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDecodeVideoKHR) gen_a(145))(commandBuffer, pDecodeInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBeginVideoCodingKHR(VkCommandBuffer commandBuffer, const VkVideoBeginCodingInfoKHR* pBeginInfo) {
  hit("vkCmdBeginVideoCodingKHR");
  split_disable("vkCmdBeginVideoCodingKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBeginVideoCodingKHR) gen_a(146))(commandBuffer, pBeginInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdControlVideoCodingKHR(VkCommandBuffer commandBuffer, const VkVideoCodingControlInfoKHR* pCodingControlInfo) {
  hit("vkCmdControlVideoCodingKHR");
  split_disable("vkCmdControlVideoCodingKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdControlVideoCodingKHR) gen_a(147))(commandBuffer, pCodingControlInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdEndVideoCodingKHR(VkCommandBuffer commandBuffer, const VkVideoEndCodingInfoKHR* pEndCodingInfo) {
  hit("vkCmdEndVideoCodingKHR");
  split_disable("vkCmdEndVideoCodingKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdEndVideoCodingKHR) gen_a(148))(commandBuffer, pEndCodingInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdEncodeVideoKHR(VkCommandBuffer commandBuffer, const VkVideoEncodeInfoKHR* pEncodeInfo) {
  hit("vkCmdEncodeVideoKHR");
  split_disable("vkCmdEncodeVideoKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdEncodeVideoKHR) gen_a(149))(commandBuffer, pEncodeInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDecompressMemoryNV(VkCommandBuffer commandBuffer, uint32_t decompressRegionCount, const VkDecompressMemoryRegionNV* pDecompressMemoryRegions) {
  hit("vkCmdDecompressMemoryNV");
  split_disable("vkCmdDecompressMemoryNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDecompressMemoryNV) gen_a(150))(commandBuffer, decompressRegionCount, pDecompressMemoryRegions);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDecompressMemoryIndirectCountNV(VkCommandBuffer commandBuffer, VkDeviceAddress indirectCommandsAddress, VkDeviceAddress indirectCommandsCountAddress, uint32_t stride) {
  hit("vkCmdDecompressMemoryIndirectCountNV");
  split_disable("vkCmdDecompressMemoryIndirectCountNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDecompressMemoryIndirectCountNV) gen_a(151))(commandBuffer, indirectCommandsAddress, indirectCommandsCountAddress, stride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBuildPartitionedAccelerationStructuresNV(VkCommandBuffer commandBuffer, const VkBuildPartitionedAccelerationStructureInfoNV* pBuildInfo) {
  hit("vkCmdBuildPartitionedAccelerationStructuresNV");
  split_disable("vkCmdBuildPartitionedAccelerationStructuresNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBuildPartitionedAccelerationStructuresNV) gen_a(152))(commandBuffer, pBuildInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDecompressMemoryEXT(VkCommandBuffer commandBuffer, const VkDecompressMemoryInfoEXT* pDecompressMemoryInfoEXT) {
  hit("vkCmdDecompressMemoryEXT");
  split_disable("vkCmdDecompressMemoryEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDecompressMemoryEXT) gen_a(153))(commandBuffer, pDecompressMemoryInfoEXT);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDecompressMemoryIndirectCountEXT(VkCommandBuffer commandBuffer, VkMemoryDecompressionMethodFlagsEXT decompressionMethod, VkDeviceAddress indirectCommandsAddress, VkDeviceAddress indirectCommandsCountAddress, uint32_t maxDecompressionCount, uint32_t stride) {
  hit("vkCmdDecompressMemoryIndirectCountEXT");
  split_disable("vkCmdDecompressMemoryIndirectCountEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDecompressMemoryIndirectCountEXT) gen_a(154))(commandBuffer, decompressionMethod, indirectCommandsAddress, indirectCommandsCountAddress, maxDecompressionCount, stride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCuLaunchKernelNVX(VkCommandBuffer commandBuffer, const VkCuLaunchInfoNVX* pLaunchInfo) {
  hit("vkCmdCuLaunchKernelNVX");
  split_disable("vkCmdCuLaunchKernelNVX");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCuLaunchKernelNVX) gen_a(155))(commandBuffer, pLaunchInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_GetDescriptorEXT(VkDevice device, const VkDescriptorGetInfoEXT* pDescriptorInfo, size_t dataSize, void* pDescriptor) {
  hit("vkGetDescriptorEXT");
  split_disable("vkGetDescriptorEXT");
  ((PFN_vkGetDescriptorEXT) gen_a(156))(device, pDescriptorInfo, dataSize, pDescriptor);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindDescriptorBuffersEXT(VkCommandBuffer commandBuffer, uint32_t bufferCount, const VkDescriptorBufferBindingInfoEXT* pBindingInfos) {
  hit("vkCmdBindDescriptorBuffersEXT");
  split_disable("vkCmdBindDescriptorBuffersEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindDescriptorBuffersEXT) gen_a(157))(commandBuffer, bufferCount, pBindingInfos);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDescriptorBufferOffsetsEXT(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout, uint32_t firstSet, uint32_t setCount, const uint32_t* pBufferIndices, const VkDeviceSize* pOffsets) {
  hit("vkCmdSetDescriptorBufferOffsetsEXT");
  split_disable("vkCmdSetDescriptorBufferOffsetsEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetDescriptorBufferOffsetsEXT) gen_a(158))(commandBuffer, pipelineBindPoint, layout, firstSet, setCount, pBufferIndices, pOffsets);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindDescriptorBufferEmbeddedSamplersEXT(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout, uint32_t set) {
  hit("vkCmdBindDescriptorBufferEmbeddedSamplersEXT");
  split_disable("vkCmdBindDescriptorBufferEmbeddedSamplersEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindDescriptorBufferEmbeddedSamplersEXT) gen_a(159))(commandBuffer, pipelineBindPoint, layout, set);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdEndRendering2KHR(VkCommandBuffer commandBuffer, const VkRenderingEndInfoKHR* pRenderingEndInfo) {
  hit("vkCmdEndRendering2KHR");
  split_disable("vkCmdEndRendering2KHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdEndRendering2KHR) gen_a(160))(commandBuffer, pRenderingEndInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBuildMicromapsEXT(VkCommandBuffer commandBuffer, uint32_t infoCount, const VkMicromapBuildInfoEXT* pInfos) {
  hit("vkCmdBuildMicromapsEXT");
  split_disable("vkCmdBuildMicromapsEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBuildMicromapsEXT) gen_a(161))(commandBuffer, infoCount, pInfos);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyMicromapEXT(VkCommandBuffer commandBuffer, const VkCopyMicromapInfoEXT* pInfo) {
  hit("vkCmdCopyMicromapEXT");
  split_disable("vkCmdCopyMicromapEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyMicromapEXT) gen_a(162))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyMicromapToMemoryEXT(VkCommandBuffer commandBuffer, const VkCopyMicromapToMemoryInfoEXT* pInfo) {
  hit("vkCmdCopyMicromapToMemoryEXT");
  split_disable("vkCmdCopyMicromapToMemoryEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyMicromapToMemoryEXT) gen_a(163))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyMemoryToMicromapEXT(VkCommandBuffer commandBuffer, const VkCopyMemoryToMicromapInfoEXT* pInfo) {
  hit("vkCmdCopyMemoryToMicromapEXT");
  split_disable("vkCmdCopyMemoryToMicromapEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyMemoryToMicromapEXT) gen_a(164))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdWriteMicromapsPropertiesEXT(VkCommandBuffer commandBuffer, uint32_t micromapCount, const VkMicromapEXT* pMicromaps, VkQueryType queryType, VkQueryPool queryPool, uint32_t firstQuery) {
  hit("vkCmdWriteMicromapsPropertiesEXT");
  split_disable("vkCmdWriteMicromapsPropertiesEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdWriteMicromapsPropertiesEXT) gen_a(165))(commandBuffer, micromapCount, pMicromaps, queryType, queryPool, firstQuery);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindTileMemoryQCOM(VkCommandBuffer commandBuffer, const VkTileMemoryBindInfoQCOM* pTileMemoryBindInfo) {
  hit("vkCmdBindTileMemoryQCOM");
  split_disable("vkCmdBindTileMemoryQCOM");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindTileMemoryQCOM) gen_a(166))(commandBuffer, pTileMemoryBindInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdOpticalFlowExecuteNV(VkCommandBuffer commandBuffer, VkOpticalFlowSessionNV session, const VkOpticalFlowExecuteInfoNV* pExecuteInfo) {
  hit("vkCmdOpticalFlowExecuteNV");
  split_disable("vkCmdOpticalFlowExecuteNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdOpticalFlowExecuteNV) gen_a(167))(commandBuffer, session, pExecuteInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDepthBias2EXT(VkCommandBuffer commandBuffer, const VkDepthBiasInfoEXT* pDepthBiasInfo) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdSetDepthBias2EXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetDepthBias2EXT) gen_b(168);
    GenTx t;
    auto v0 = t.arr(pDepthBiasInfo, 1);
    if (t.skip) vs_gen_skip("vkCmdSetDepthBias2EXT");
    else if (t.ok && f) bq_info1(f, c->b, v0);
    else b_state_bad(c, "vkCmdSetDepthBias2EXT");
  }
  ((PFN_vkCmdSetDepthBias2EXT) gen_a(168))(commandBuffer, pDepthBiasInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindShadersEXT(VkCommandBuffer commandBuffer, uint32_t stageCount, const VkShaderStageFlagBits* pStages, const VkShaderEXT* pShaders) {
  hit("vkCmdBindShadersEXT");
  split_disable("vkCmdBindShadersEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindShadersEXT) gen_a(169))(commandBuffer, stageCount, pStages, pShaders);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CmdBeginGpaSessionAMD(VkCommandBuffer commandBuffer, VkGpaSessionAMD gpaSession) {
  hit("vkCmdBeginGpaSessionAMD");
  split_disable("vkCmdBeginGpaSessionAMD");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  return ((PFN_vkCmdBeginGpaSessionAMD) gen_a(170))(commandBuffer, gpaSession);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CmdEndGpaSessionAMD(VkCommandBuffer commandBuffer, VkGpaSessionAMD gpaSession) {
  hit("vkCmdEndGpaSessionAMD");
  split_disable("vkCmdEndGpaSessionAMD");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  return ((PFN_vkCmdEndGpaSessionAMD) gen_a(171))(commandBuffer, gpaSession);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_CmdBeginGpaSampleAMD(VkCommandBuffer commandBuffer, VkGpaSessionAMD gpaSession, const VkGpaSampleBeginInfoAMD* pGpaSampleBeginInfo, uint32_t* pSampleID) {
  hit("vkCmdBeginGpaSampleAMD");
  split_disable("vkCmdBeginGpaSampleAMD");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  return ((PFN_vkCmdBeginGpaSampleAMD) gen_a(172))(commandBuffer, gpaSession, pGpaSampleBeginInfo, pSampleID);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdEndGpaSampleAMD(VkCommandBuffer commandBuffer, VkGpaSessionAMD gpaSession, uint32_t sampleID) {
  hit("vkCmdEndGpaSampleAMD");
  split_disable("vkCmdEndGpaSampleAMD");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdEndGpaSampleAMD) gen_a(173))(commandBuffer, gpaSession, sampleID);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyGpaSessionResultsAMD(VkCommandBuffer commandBuffer, VkGpaSessionAMD gpaSession) {
  hit("vkCmdCopyGpaSessionResultsAMD");
  split_disable("vkCmdCopyGpaSessionResultsAMD");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyGpaSessionResultsAMD) gen_a(174))(commandBuffer, gpaSession);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDescriptorBufferOffsets2EXT(VkCommandBuffer commandBuffer, const VkSetDescriptorBufferOffsetsInfoEXT* pSetDescriptorBufferOffsetsInfo) {
  hit("vkCmdSetDescriptorBufferOffsets2EXT");
  split_disable("vkCmdSetDescriptorBufferOffsets2EXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetDescriptorBufferOffsets2EXT) gen_a(175))(commandBuffer, pSetDescriptorBufferOffsetsInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindDescriptorBufferEmbeddedSamplers2EXT(VkCommandBuffer commandBuffer, const VkBindDescriptorBufferEmbeddedSamplersInfoEXT* pBindDescriptorBufferEmbeddedSamplersInfo) {
  hit("vkCmdBindDescriptorBufferEmbeddedSamplers2EXT");
  split_disable("vkCmdBindDescriptorBufferEmbeddedSamplers2EXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindDescriptorBufferEmbeddedSamplers2EXT) gen_a(176))(commandBuffer, pBindDescriptorBufferEmbeddedSamplersInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetRenderingAttachmentLocations(VkCommandBuffer commandBuffer, const VkRenderingAttachmentLocationInfo* pLocationInfo) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdSetRenderingAttachmentLocations");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetRenderingAttachmentLocations) gen_b(177);
    GenTx t;
    auto v0 = t.arr(pLocationInfo, 1);
    if (t.skip) vs_gen_skip("vkCmdSetRenderingAttachmentLocations");
    else if (t.ok && f) bq_drain(), f(c->b, v0);
    else b_state_bad(c, "vkCmdSetRenderingAttachmentLocations");
  }
  ((PFN_vkCmdSetRenderingAttachmentLocations) gen_a(177))(commandBuffer, pLocationInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetRenderingInputAttachmentIndices(VkCommandBuffer commandBuffer, const VkRenderingInputAttachmentIndexInfo* pInputAttachmentIndexInfo) {
  Cb *c = cb_hot(commandBuffer);
  HotLock lk(g.mu);
  hit("vkCmdSetRenderingInputAttachmentIndices");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetRenderingInputAttachmentIndices) gen_b(178);
    GenTx t;
    auto v0 = t.arr(pInputAttachmentIndexInfo, 1);
    if (t.skip) vs_gen_skip("vkCmdSetRenderingInputAttachmentIndices");
    else if (t.ok && f) bq_drain(), f(c->b, v0);
    else b_state_bad(c, "vkCmdSetRenderingInputAttachmentIndices");
  }
  ((PFN_vkCmdSetRenderingInputAttachmentIndices) gen_a(178))(commandBuffer, pInputAttachmentIndexInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDepthClampRangeEXT(VkCommandBuffer commandBuffer, VkDepthClampModeEXT depthClampMode, const VkDepthClampRangeEXT* pDepthClampRange) {
  Cb *c = cb_hot(commandBuffer);
  hit("vkCmdSetDepthClampRangeEXT");
  if (c && c->b_recording) {
    auto f = (PFN_vkCmdSetDepthClampRangeEXT) gen_b(179);
    if (f) bq_drain(), f(c->b, depthClampMode, pDepthClampRange);
    else b_state_bad(c, "vkCmdSetDepthClampRangeEXT");
  }
  ((PFN_vkCmdSetDepthClampRangeEXT) gen_a(179))(commandBuffer, depthClampMode, pDepthClampRange);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdConvertCooperativeVectorMatrixNV(VkCommandBuffer commandBuffer, uint32_t infoCount, const VkConvertCooperativeVectorMatrixInfoNV* pInfos) {
  hit("vkCmdConvertCooperativeVectorMatrixNV");
  split_disable("vkCmdConvertCooperativeVectorMatrixNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdConvertCooperativeVectorMatrixNV) gen_a(180))(commandBuffer, infoCount, pInfos);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDispatchTileQCOM(VkCommandBuffer commandBuffer, const VkDispatchTileInfoQCOM* pDispatchTileInfo) {
  hit("vkCmdDispatchTileQCOM");
  split_disable("vkCmdDispatchTileQCOM");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDispatchTileQCOM) gen_a(181))(commandBuffer, pDispatchTileInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBeginPerTileExecutionQCOM(VkCommandBuffer commandBuffer, const VkPerTileBeginInfoQCOM* pPerTileBeginInfo) {
  hit("vkCmdBeginPerTileExecutionQCOM");
  split_disable("vkCmdBeginPerTileExecutionQCOM");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBeginPerTileExecutionQCOM) gen_a(182))(commandBuffer, pPerTileBeginInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdEndPerTileExecutionQCOM(VkCommandBuffer commandBuffer, const VkPerTileEndInfoQCOM* pPerTileEndInfo) {
  hit("vkCmdEndPerTileExecutionQCOM");
  split_disable("vkCmdEndPerTileExecutionQCOM");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdEndPerTileExecutionQCOM) gen_a(183))(commandBuffer, pPerTileEndInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBeginShaderInstrumentationARM(VkCommandBuffer commandBuffer, VkShaderInstrumentationARM instrumentation) {
  hit("vkCmdBeginShaderInstrumentationARM");
  split_disable("vkCmdBeginShaderInstrumentationARM");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBeginShaderInstrumentationARM) gen_a(184))(commandBuffer, instrumentation);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdEndShaderInstrumentationARM(VkCommandBuffer commandBuffer) {
  hit("vkCmdEndShaderInstrumentationARM");
  split_disable("vkCmdEndShaderInstrumentationARM");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdEndShaderInstrumentationARM) gen_a(185))(commandBuffer);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyTensorARM(VkCommandBuffer commandBuffer, const VkCopyTensorInfoARM* pCopyTensorInfo) {
  hit("vkCmdCopyTensorARM");
  split_disable("vkCmdCopyTensorARM");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyTensorARM) gen_a(186))(commandBuffer, pCopyTensorInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDispatchDataGraphARM(VkCommandBuffer commandBuffer, VkDataGraphPipelineSessionARM session, const VkDataGraphPipelineDispatchInfoARM* pInfo) {
  hit("vkCmdDispatchDataGraphARM");
  split_disable("vkCmdDispatchDataGraphARM");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDispatchDataGraphARM) gen_a(187))(commandBuffer, session, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetComputeOccupancyPriorityNV(VkCommandBuffer commandBuffer, const VkComputeOccupancyPriorityParametersNV* pParameters) {
  hit("vkCmdSetComputeOccupancyPriorityNV");
  split_disable("vkCmdSetComputeOccupancyPriorityNV");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetComputeOccupancyPriorityNV) gen_a(188))(commandBuffer, pParameters);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_WriteSamplerDescriptorsEXT(VkDevice device, uint32_t samplerCount, const VkSamplerCreateInfo* pSamplers, const VkHostAddressRangeEXT* pDescriptors) {
  hit("vkWriteSamplerDescriptorsEXT");
  split_disable("vkWriteSamplerDescriptorsEXT");
  return ((PFN_vkWriteSamplerDescriptorsEXT) gen_a(189))(device, samplerCount, pSamplers, pDescriptors);
}

VKAPI_ATTR VkResult VKAPI_CALL gx_WriteResourceDescriptorsEXT(VkDevice device, uint32_t resourceCount, const VkResourceDescriptorInfoEXT* pResources, const VkHostAddressRangeEXT* pDescriptors) {
  hit("vkWriteResourceDescriptorsEXT");
  split_disable("vkWriteResourceDescriptorsEXT");
  return ((PFN_vkWriteResourceDescriptorsEXT) gen_a(190))(device, resourceCount, pResources, pDescriptors);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindSamplerHeapEXT(VkCommandBuffer commandBuffer, const VkBindHeapInfoEXT* pBindInfo) {
  hit("vkCmdBindSamplerHeapEXT");
  split_disable("vkCmdBindSamplerHeapEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindSamplerHeapEXT) gen_a(191))(commandBuffer, pBindInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindResourceHeapEXT(VkCommandBuffer commandBuffer, const VkBindHeapInfoEXT* pBindInfo) {
  hit("vkCmdBindResourceHeapEXT");
  split_disable("vkCmdBindResourceHeapEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindResourceHeapEXT) gen_a(192))(commandBuffer, pBindInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdPushDataEXT(VkCommandBuffer commandBuffer, const VkPushDataInfoEXT* pPushDataInfo) {
  hit("vkCmdPushDataEXT");
  split_disable("vkCmdPushDataEXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdPushDataEXT) gen_a(193))(commandBuffer, pPushDataInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyMemoryKHR(VkCommandBuffer commandBuffer, const VkCopyDeviceMemoryInfoKHR* pCopyMemoryInfo) {
  hit("vkCmdCopyMemoryKHR");
  split_disable("vkCmdCopyMemoryKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyMemoryKHR) gen_a(194))(commandBuffer, pCopyMemoryInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyMemoryToImageKHR(VkCommandBuffer commandBuffer, const VkCopyDeviceMemoryImageInfoKHR* pCopyMemoryInfo) {
  hit("vkCmdCopyMemoryToImageKHR");
  split_disable("vkCmdCopyMemoryToImageKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyMemoryToImageKHR) gen_a(195))(commandBuffer, pCopyMemoryInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyImageToMemoryKHR(VkCommandBuffer commandBuffer, const VkCopyDeviceMemoryImageInfoKHR* pCopyMemoryInfo) {
  hit("vkCmdCopyImageToMemoryKHR");
  split_disable("vkCmdCopyImageToMemoryKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyImageToMemoryKHR) gen_a(196))(commandBuffer, pCopyMemoryInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdUpdateMemoryKHR(VkCommandBuffer commandBuffer, const VkDeviceAddressRangeKHR* pDstRange, VkAddressCommandFlagsKHR dstFlags, VkDeviceSize dataSize, const void* pData) {
  hit("vkCmdUpdateMemoryKHR");
  split_disable("vkCmdUpdateMemoryKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdUpdateMemoryKHR) gen_a(197))(commandBuffer, pDstRange, dstFlags, dataSize, pData);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdFillMemoryKHR(VkCommandBuffer commandBuffer, const VkDeviceAddressRangeKHR* pDstRange, VkAddressCommandFlagsKHR dstFlags, uint32_t data) {
  hit("vkCmdFillMemoryKHR");
  split_disable("vkCmdFillMemoryKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdFillMemoryKHR) gen_a(198))(commandBuffer, pDstRange, dstFlags, data);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdCopyQueryPoolResultsToMemoryKHR(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount, const VkStridedDeviceAddressRangeKHR* pDstRange, VkAddressCommandFlagsKHR dstFlags, VkQueryResultFlags queryResultFlags) {
  hit("vkCmdCopyQueryPoolResultsToMemoryKHR");
  split_disable("vkCmdCopyQueryPoolResultsToMemoryKHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdCopyQueryPoolResultsToMemoryKHR) gen_a(199))(commandBuffer, queryPool, firstQuery, queryCount, pDstRange, dstFlags, queryResultFlags);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBeginConditionalRendering2EXT(VkCommandBuffer commandBuffer, const VkConditionalRenderingBeginInfo2EXT* pConditionalRenderingBegin) {
  hit("vkCmdBeginConditionalRendering2EXT");
  split_disable("vkCmdBeginConditionalRendering2EXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBeginConditionalRendering2EXT) gen_a(200))(commandBuffer, pConditionalRenderingBegin);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindTransformFeedbackBuffers2EXT(VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount, const VkBindTransformFeedbackBuffer2InfoEXT* pBindingInfos) {
  hit("vkCmdBindTransformFeedbackBuffers2EXT");
  split_disable("vkCmdBindTransformFeedbackBuffers2EXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindTransformFeedbackBuffers2EXT) gen_a(201))(commandBuffer, firstBinding, bindingCount, pBindingInfos);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBeginTransformFeedback2EXT(VkCommandBuffer commandBuffer, uint32_t firstCounterRange, uint32_t counterRangeCount, const VkBindTransformFeedbackBuffer2InfoEXT* pCounterInfos) {
  hit("vkCmdBeginTransformFeedback2EXT");
  split_disable("vkCmdBeginTransformFeedback2EXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBeginTransformFeedback2EXT) gen_a(202))(commandBuffer, firstCounterRange, counterRangeCount, pCounterInfos);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdEndTransformFeedback2EXT(VkCommandBuffer commandBuffer, uint32_t firstCounterRange, uint32_t counterRangeCount, const VkBindTransformFeedbackBuffer2InfoEXT* pCounterInfos) {
  hit("vkCmdEndTransformFeedback2EXT");
  split_disable("vkCmdEndTransformFeedback2EXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdEndTransformFeedback2EXT) gen_a(203))(commandBuffer, firstCounterRange, counterRangeCount, pCounterInfos);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawIndirectByteCount2EXT(VkCommandBuffer commandBuffer, uint32_t instanceCount, uint32_t firstInstance, const VkBindTransformFeedbackBuffer2InfoEXT* pCounterInfo, uint32_t counterOffset, uint32_t vertexStride) {
  hit("vkCmdDrawIndirectByteCount2EXT");
  split_disable("vkCmdDrawIndirectByteCount2EXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawIndirectByteCount2EXT) gen_a(204))(commandBuffer, instanceCount, firstInstance, pCounterInfo, counterOffset, vertexStride);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdWriteMarkerToMemoryAMD(VkCommandBuffer commandBuffer, const VkMemoryMarkerInfoAMD* pInfo) {
  hit("vkCmdWriteMarkerToMemoryAMD");
  split_disable("vkCmdWriteMarkerToMemoryAMD");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdWriteMarkerToMemoryAMD) gen_a(205))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindIndexBuffer3KHR(VkCommandBuffer commandBuffer, const VkBindIndexBuffer3InfoKHR* pInfo) {
  hit("vkCmdBindIndexBuffer3KHR");
  split_disable("vkCmdBindIndexBuffer3KHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindIndexBuffer3KHR) gen_a(206))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdBindVertexBuffers3KHR(VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount, const VkBindVertexBuffer3InfoKHR* pBindingInfos) {
  hit("vkCmdBindVertexBuffers3KHR");
  split_disable("vkCmdBindVertexBuffers3KHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdBindVertexBuffers3KHR) gen_a(207))(commandBuffer, firstBinding, bindingCount, pBindingInfos);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawIndirect2KHR(VkCommandBuffer commandBuffer, const VkDrawIndirect2InfoKHR* pInfo) {
  hit("vkCmdDrawIndirect2KHR");
  split_disable("vkCmdDrawIndirect2KHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawIndirect2KHR) gen_a(208))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawIndexedIndirect2KHR(VkCommandBuffer commandBuffer, const VkDrawIndirect2InfoKHR* pInfo) {
  hit("vkCmdDrawIndexedIndirect2KHR");
  split_disable("vkCmdDrawIndexedIndirect2KHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawIndexedIndirect2KHR) gen_a(209))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawIndirectCount2KHR(VkCommandBuffer commandBuffer, const VkDrawIndirectCount2InfoKHR* pInfo) {
  hit("vkCmdDrawIndirectCount2KHR");
  split_disable("vkCmdDrawIndirectCount2KHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawIndirectCount2KHR) gen_a(210))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawIndexedIndirectCount2KHR(VkCommandBuffer commandBuffer, const VkDrawIndirectCount2InfoKHR* pInfo) {
  hit("vkCmdDrawIndexedIndirectCount2KHR");
  split_disable("vkCmdDrawIndexedIndirectCount2KHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawIndexedIndirectCount2KHR) gen_a(211))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawMeshTasksIndirect2EXT(VkCommandBuffer commandBuffer, const VkDrawIndirect2InfoKHR* pInfo) {
  hit("vkCmdDrawMeshTasksIndirect2EXT");
  split_disable("vkCmdDrawMeshTasksIndirect2EXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawMeshTasksIndirect2EXT) gen_a(212))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDrawMeshTasksIndirectCount2EXT(VkCommandBuffer commandBuffer, const VkDrawIndirectCount2InfoKHR* pInfo) {
  hit("vkCmdDrawMeshTasksIndirectCount2EXT");
  split_disable("vkCmdDrawMeshTasksIndirectCount2EXT");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDrawMeshTasksIndirectCount2EXT) gen_a(213))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdDispatchIndirect2KHR(VkCommandBuffer commandBuffer, const VkDispatchIndirect2InfoKHR* pInfo) {
  hit("vkCmdDispatchIndirect2KHR");
  split_disable("vkCmdDispatchIndirect2KHR");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdDispatchIndirect2KHR) gen_a(214))(commandBuffer, pInfo);
}

VKAPI_ATTR void VKAPI_CALL gx_CmdSetDispatchParametersARM(VkCommandBuffer commandBuffer, const VkDispatchParametersARM* pDispatchParameters) {
  hit("vkCmdSetDispatchParametersARM");
  split_disable("vkCmdSetDispatchParametersARM");
  {
    std::lock_guard lk(g.mu);
    bind_flush(cb_of(commandBuffer), true, false);
  }
  ((PFN_vkCmdSetDispatchParametersARM) gen_a(215))(commandBuffer, pDispatchParameters);
}
