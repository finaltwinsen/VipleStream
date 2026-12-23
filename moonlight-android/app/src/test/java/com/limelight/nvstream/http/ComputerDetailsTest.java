package com.limelight.nvstream.http;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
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

    /** 主機更新過、又清掉這台的配對：版號要跟著這次的回應，不然會一直標成比 app 舊。 */
    @Test
    public void unpairedAnswerUpdatesTheServerVersion() {
        ComputerDetails known = new ComputerDetails();
        known.isVipleStreamPeer = true;
        known.vipleStreamVersion = "2.1.195";
        ComputerDetails answer = new ComputerDetails();
        answer.pairState = PairingManager.PairState.NOT_PAIRED;
        answer.isVipleStreamPeer = true;
        answer.vipleStreamProtocol = "1";
        answer.vipleStreamVersion = "2.1.196";
        ComputerDetails out = ComputerDetails.unpairedStateOnly(known, answer);
        assertTrue(out.isVipleStreamPeer);
        assertEquals("2.1.196", out.vipleStreamVersion);
        assertEquals("2.1.195", known.vipleStreamVersion);

        // 不是 VipleStream 的回應不動原本的
        ComputerDetails other = new ComputerDetails();
        other.pairState = PairingManager.PairState.NOT_PAIRED;
        assertEquals("2.1.195", ComputerDetails.unpairedStateOnly(known, other).vipleStreamVersion);
    }

    /** 只能走中繼的主機，App 剛開時還沒有連通過的位址：拿存過的頂著，才開得了遊戲。 */
    @Test
    public void relayOnlyHostBorrowsASavedAddress() {
        ComputerDetails details = new ComputerDetails();
        details.guessActiveAddress();
        assertNull(details.activeAddress);
        assertFalse(details.activeAddressGuessed);

        details.manualAddress = new ComputerDetails.AddressTuple("198.51.100.1", 47989);
        details.localAddress = new ComputerDetails.AddressTuple("192.0.2.1", 47989);
        details.guessActiveAddress();
        assertEquals(details.localAddress, details.activeAddress);
        assertTrue(details.activeAddressGuessed);
    }

    /** 連通過的位址不換。 */
    @Test
    public void aWorkingAddressIsKept() {
        ComputerDetails details = new ComputerDetails();
        details.localAddress = new ComputerDetails.AddressTuple("192.0.2.1", 47989);
        details.activeAddress = new ComputerDetails.AddressTuple("198.51.100.1", 47989);
        details.guessActiveAddress();
        assertEquals("198.51.100.1", details.activeAddress.address);
        assertFalse(details.activeAddressGuessed);
    }
}
