package com.limelight.nvstream;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class RelativeMousePolicyTest {
    @Test
    public void hostWithoutTheElementKeepsLegacyPackets() {
        // 舊 host、上游 Sunshine：<VipleStreamInput> 不存在，解析成 0
        assertFalse(RelativeMousePolicy.useCumulativePackets(0));
    }

    @Test
    public void hostDeclaringBitZeroGetsCumulativePackets() {
        assertTrue(RelativeMousePolicy.useCumulativePackets(1));
        // 之後多出來的能力 bit 不影響 bit 0
        assertTrue(RelativeMousePolicy.useCumulativePackets(0x7));
        assertTrue(RelativeMousePolicy.useCumulativePackets(0x80000001));
    }

    @Test
    public void otherBitsAloneDoNotEnableIt() {
        assertFalse(RelativeMousePolicy.useCumulativePackets(0x2));
        assertFalse(RelativeMousePolicy.useCumulativePackets(0xFFFFFFFE));
    }

    @Test
    public void bitValueMatchesTheHostDeclaration() {
        // host 的 nvhttp.cpp 送 <VipleStreamInput>1</VipleStreamInput>；Qt client 也是看 (value & 1)
        assertTrue(RelativeMousePolicy.SERVER_INPUT_REL_MOUSE_CUMULATIVE == 1);
    }
}
