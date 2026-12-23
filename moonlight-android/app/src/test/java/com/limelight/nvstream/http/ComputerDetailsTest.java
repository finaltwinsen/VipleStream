package com.limelight.nvstream.http;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class ComputerDetailsTest {
    /** §HOST-OUTDATED：「檢視詳細資料」要有主機版號；原版 Sunshine／GFE 沒有這一行，認不得的內容不照抄。 */
    @Test
    public void detailsTextHasServerVersionOnlyForVipleStreamHosts() {
        ComputerDetails details = new ComputerDetails();
        assertFalse(details.toString().contains("VipleStream"));
        details.isVipleStreamPeer = true;
        assertTrue(details.toString().contains("VipleStream Server Version: ?\n"));
        details.vipleStreamVersion = "v2.1.195";
        assertTrue(details.toString().contains("VipleStream Server Version: 2.1.195\n"));
        details.vipleStreamVersion = "2.1\nPair State: PAIRED";
        assertTrue(details.toString().contains("VipleStream Server Version: ?\n"));
    }
}
