package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class FrucTexturePoolTest {
    @Test
    public void textureReturnsOnlyAfterBothSidesReleaseIt() {
        final FrucTexturePool p = new FrucTexturePool(new int[] {11, 12});
        final int a = p.acquire(0);
        p.retain(a);                       // 排進顯示
        final int b = p.acquire(0);
        Assert.assertNotEquals(a, b);
        Assert.assertEquals(0, p.acquire(5));   // 都在用：等到時限就放棄
        p.release(a);
        Assert.assertEquals(0, p.acquire(0));   // 顯示端還沒放
        p.release(a);
        Assert.assertEquals(a, p.acquire(0));
        p.release(99);                     // 不認得的編號不影響
        p.release(b);
        p.release(b);                      // 多放一次不會變成負的
        Assert.assertEquals(1, p.freeCount());
        Assert.assertEquals(b, p.acquire(0));
    }

    @Test
    public void fenceIsHandedOverOnce() {
        final FrucTexturePool p = new FrucTexturePool(new int[] {7});
        Assert.assertEquals(0L, p.setFence(7, 100L));
        Assert.assertEquals(100L, p.setFence(7, 200L));
        Assert.assertEquals(200L, p.takeFence(7));
        Assert.assertEquals(0L, p.takeFence(7));
        Assert.assertEquals(300L, p.setFence(8, 300L));  // 不認得：原樣退回，呼叫端刪掉
    }

    @Test(timeout = 5000)
    public void closeWakesAWaitingThread() throws Exception {
        final FrucTexturePool p = new FrucTexturePool(new int[] {1});
        Assert.assertEquals(1, p.acquire(0));
        final int[] got = {-1};
        final Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                got[0] = p.acquire(60_000);
            }
        });
        t.start();
        Thread.sleep(50);
        p.close();
        t.join();
        Assert.assertEquals(0, got[0]);
    }
}
