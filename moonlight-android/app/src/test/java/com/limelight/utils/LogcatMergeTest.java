package com.limelight.utils;

import static org.junit.Assert.assertEquals;

import org.junit.Test;

public class LogcatMergeTest {
    @Test
    public void noSnapshotKeepsEnd() {
        assertEquals("a\nb\n", LogcatMerge.merge(null, "a\nb\n"));
        assertEquals("a\nb\n", LogcatMerge.merge("", "a\nb\n"));
    }

    @Test
    public void bufferNotRotatedKeepsEndOnly() {
        assertEquals("s1\ns2\ne1\n", LogcatMerge.merge("s1\ns2\n", "s1\ns2\ne1\n"));
    }

    @Test
    public void overlapAddsOnlyMissingHead() {
        assertEquals("s1\ns2\ns3\ne1\n", LogcatMerge.merge("s1\ns2\ns3\n", "s2\ns3\ne1\n"));
    }

    @Test
    public void gapAddsWholeSnapshotAndMarker() {
        assertEquals("s1\ns2\n" + LogcatMerge.GAP_MARKER + "e1\n", LogcatMerge.merge("s1\ns2", "e1\n"));
    }

    @Test
    public void matchesWholeLinesOnly() {
        // 結束的第一行「s2」只出現在快照某行的中間，不算重疊
        assertEquals("xs2y\n" + LogcatMerge.GAP_MARKER + "s2\n", LogcatMerge.merge("xs2y\n", "s2\n"));
    }

    @Test
    public void emptyEndKeepsSnapshot() {
        assertEquals("s1\n", LogcatMerge.merge("s1", ""));
    }
}
