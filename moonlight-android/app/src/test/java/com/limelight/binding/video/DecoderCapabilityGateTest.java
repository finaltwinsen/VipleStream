package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

import java.util.concurrent.atomic.AtomicInteger;

public class DecoderCapabilityGateTest {
    private static DecoderCapabilityGate.Question<Boolean> yes() {
        return () -> Boolean.TRUE;
    }

    private static DecoderCapabilityGate.Question<Boolean> no() {
        return () -> Boolean.FALSE;
    }

    private static DecoderCapabilityGate.Question<Boolean> throwing() {
        return () -> {
            throw new IllegalArgumentException("vendor probe failed");
        };
    }

    private static DecoderCapabilityGate.Question<DecoderCapabilityGate.Answer> answer(DecoderCapabilityGate.Answer value) {
        return () -> value;
    }

    private static DecoderCapabilityGate.Question<DecoderCapabilityGate.Answer> answerThrowing() {
        return () -> {
            throw new IllegalStateException("vendor probe failed");
        };
    }

    @Test
    public void referenceProbeFailureDoesNotVetoCandidate() {
        Assert.assertTrue(DecoderCapabilityGate.candidateFallsBack(yes(), throwing()));
    }

    @Test
    public void candidateProbeFailureCannotWin() {
        Assert.assertFalse(DecoderCapabilityGate.candidateFallsBack(throwing(), no()));
        Assert.assertFalse(DecoderCapabilityGate.candidateFallsBack(throwing(), yes()));
        Assert.assertFalse(DecoderCapabilityGate.candidateFallsBack(throwing(), throwing()));
    }

    @Test
    public void referenceMeetingPointVetoesCandidate() {
        Assert.assertFalse(DecoderCapabilityGate.candidateFallsBack(yes(), yes()));
        Assert.assertTrue(DecoderCapabilityGate.candidateFallsBack(yes(), no()));
        Assert.assertFalse(DecoderCapabilityGate.candidateFallsBack(no(), no()));
    }

    @Test
    public void missingReferenceLeavesCandidateDecisionAlone() {
        Assert.assertTrue(DecoderCapabilityGate.candidateFallsBack(yes(), null));
        Assert.assertFalse(DecoderCapabilityGate.candidateFallsBack(no(), null));
        Assert.assertFalse(DecoderCapabilityGate.candidateFallsBack(throwing(), null));
    }

    @Test
    public void performancePointExceptionFallsBackToAchievableFrameRate() {
        AtomicInteger fallbackCalls = new AtomicInteger();
        boolean met = DecoderCapabilityGate.meetsPerformancePoint(
                answerThrowing(),
                () -> {
                    fallbackCalls.incrementAndGet();
                    return DecoderCapabilityGate.Answer.MET;
                },
                answer(DecoderCapabilityGate.Answer.NOT_MET));
        Assert.assertTrue(met);
        Assert.assertEquals(1, fallbackCalls.get());
    }

    @Test
    public void performancePointExceptionFallsThroughToSizeAndRate() {
        boolean met = DecoderCapabilityGate.meetsPerformancePoint(
                answerThrowing(),
                answer(DecoderCapabilityGate.Answer.NO_DATA),
                answer(DecoderCapabilityGate.Answer.MET));
        Assert.assertTrue(met);
    }

    @Test
    public void performancePointNotMetDoesNotFallBack() {
        AtomicInteger fallbackCalls = new AtomicInteger();
        boolean met = DecoderCapabilityGate.meetsPerformancePoint(
                answer(DecoderCapabilityGate.Answer.NOT_MET),
                () -> {
                    fallbackCalls.incrementAndGet();
                    return DecoderCapabilityGate.Answer.MET;
                },
                answer(DecoderCapabilityGate.Answer.MET));
        Assert.assertFalse(met);
        Assert.assertEquals(0, fallbackCalls.get());
    }

    @Test
    public void performancePointMetShortCircuits() {
        boolean met = DecoderCapabilityGate.meetsPerformancePoint(
                answer(DecoderCapabilityGate.Answer.MET),
                answerThrowing(),
                answerThrowing());
        Assert.assertTrue(met);
    }

    @Test
    public void performancePointNoDataFallsBack() {
        boolean met = DecoderCapabilityGate.meetsPerformancePoint(
                answer(DecoderCapabilityGate.Answer.NO_DATA),
                answer(DecoderCapabilityGate.Answer.NOT_MET),
                answer(DecoderCapabilityGate.Answer.MET));
        Assert.assertFalse(met);
    }

    @Test
    public void achievableFrameRateExceptionReturnsFalseWithoutSizeFallback() {
        AtomicInteger sizeCalls = new AtomicInteger();
        boolean met = DecoderCapabilityGate.meetsPerformancePoint(
                answerThrowing(),
                answerThrowing(),
                () -> {
                    sizeCalls.incrementAndGet();
                    return DecoderCapabilityGate.Answer.MET;
                });
        Assert.assertFalse(met);
        Assert.assertEquals(0, sizeCalls.get());
    }

    @Test
    public void achievableFrameRateNoDataFallsThroughToSize() {
        boolean met = DecoderCapabilityGate.meetsPerformancePoint(
                answerThrowing(),
                answer(DecoderCapabilityGate.Answer.NO_DATA),
                answer(DecoderCapabilityGate.Answer.MET));
        Assert.assertTrue(met);
    }

    @Test
    public void sizeAndRateExceptionReturnsFalse() {
        Assert.assertFalse(DecoderCapabilityGate.meetsPerformancePoint(
                answerThrowing(),
                answer(DecoderCapabilityGate.Answer.NO_DATA),
                answerThrowing()));
    }
}
