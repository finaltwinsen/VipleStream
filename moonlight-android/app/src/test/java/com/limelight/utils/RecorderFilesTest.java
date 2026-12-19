package com.limelight.utils;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

import java.io.File;
import java.nio.file.Files;

import org.junit.Test;

public class RecorderFilesTest {
    private static File tempDir() throws Exception {
        return Files.createTempDirectory("recfiles").toFile();
    }

    @Test
    public void shortSessionStaysInHead() throws Exception {
        File dir = tempDir();
        RecorderFiles f = new RecorderFiles(dir, 20, 20);
        f.reset();
        f.write("a1\n");
        f.write("a2\n");
        f.close();
        assertEquals("a1\na2\n", RecorderFiles.read(dir));
    }

    @Test
    public void headKeptTailRotatesAndMarksDrop() throws Exception {
        File dir = tempDir();
        RecorderFiles f = new RecorderFiles(dir, 6, 6);
        f.reset();
        for (int i = 0; i < 9; i++) {
            f.write("L" + i + "\n");  // 每行 3 位元組
        }
        f.close();
        String text = RecorderFiles.read(dir);
        // head：L0 L1；tail 每檔兩行：L2L3 → L4L5 → L6L7（丟 L2L3、標記）→ 標記太長，下一行就換檔
        assertTrue(text, text.startsWith("L0\nL1\n"));
        assertTrue(text, text.endsWith("L8\n"));
        assertTrue(text, text.contains("[VIPLE-LOGDROP] recorder dropped"));
        assertTrue(text, !text.contains("L2\n"));
    }

    @Test
    public void resetClearsPreviousSession() throws Exception {
        File dir = tempDir();
        RecorderFiles f = new RecorderFiles(dir, 6, 6);
        f.reset();
        for (int i = 0; i < 9; i++) {
            f.write("L" + i + "\n");
        }
        f.reset();
        f.write("N\n");
        f.close();
        assertEquals("N\n", RecorderFiles.read(dir));
    }

    @Test
    public void readMissingDirIsEmpty() throws Exception {
        assertEquals("", RecorderFiles.read(new File(tempDir(), "none")));
    }

    @Test
    public void mergeWithEndDumpRemovesOverlap() throws Exception {
        File dir = tempDir();
        RecorderFiles f = new RecorderFiles(dir, 1024, 1024);
        f.reset();
        f.write("s1\n");
        f.write("s2\n");
        f.write("s3\n");
        f.close();
        assertEquals("s1\ns2\ns3\ne1\n", LogcatMerge.merge(RecorderFiles.read(dir), "s2\ns3\ne1\n"));
    }
}
