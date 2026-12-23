package com.limelight.binding.video;

/**
 * 一場串流的補幀狀態機：什麼時候補、什麼時候不補、不補時主機該送多少幀。
 *
 * <p>規則跟桌面版 moonlight-qt/app/streaming/frucsession.h 是同一張表，狀態名、原因名、時間都要一樣，改的時候兩邊一起改。
 * 補幀只剩「主機算向量、client 補」這一種：補不了就請主機改送全幀，不自己估，也不在串流中自動恢復
 * （中途改幀率會跳一格，來回切換比不補更難看）。</p>
 *
 * <p>純邏輯，不碰 Android API，單元測試見 FrucSessionTest。只由繪製執行緒推進；跨執行緒的保護由 {@link FlatMvStore} 負責。</p>
 */
public final class FrucSession {

    /** 不補幀的原因。名字給程式與測試用，{@link #code} 寫進 log（兩端相同，查 log 才不用分平台）。 */
    public enum Reason {
        None("none"),
        UserPaused("user_paused"),
        // 開場前就知道
        HostUnsupported("host_unsupported"),
        HostTooOld("host_too_old"),
        Yuv444("yuv444"),
        PyroWave("pyrowave"),
        HeadsetDesktop("headset_desktop"),
        ClientPlatform("client_platform"),
        // /launch 的回覆
        HostRefused("host_refused"),
        // 渲染器
        RendererCannot("renderer_cannot"),
        InitFailed("init_failed"),
        // 串流中
        NoVectors("no_vectors"),
        VectorsMissing("vectors_missing"),
        HostBusy("host_busy"),
        WarpTooSlow("warp_too_slow"),
        RenderSlow("render_slow"),
        /** 停補後還是跟不上，留在低幀率直接顯示。跟 RenderSlow 要顯示的字不同，所以分開。 */
        CannotKeepUp("cannot_keep_up");

        public final String code;

        Reason(String code) {
            this.code = code;
        }
    }

    public enum State {
        NotPlanned("not_planned"),
        Waiting("waiting"),
        Running("running"),
        Observing("observing"),
        StoppedFull("stopped_full"),
        StoppedHalf("stopped_half"),
        UserPaused("user_paused"),
        Resuming("resuming");

        public final String code;

        State(String code) {
            this.code = code;
        }
    }

    /** 等第一張向量的上限：滿 2 秒而且至少看過 10 張；幀率很低時最晚 2.5 秒。 */
    static final long WAIT_MS = 2000L;
    static final int WAIT_FRAMES = 10;
    static final long WAIT_MAX_MS = 2500L;
    /** 兩張之間最多算這麼久：網路斷掉或解碼器重建時沒有畫面，不算主機沒送。 */
    static final long MAX_STEP_MS = 500L;
    /** 連續幾個 10 秒窗超標才動作。 */
    static final int BAD_WINDOWS = 2;
    /** 恢復時：連續幾張有向量、而且間隔夠長（主機真的改回半幀了）才開始補。 */
    static final int RESUME_FRAMES = 3;
    static final double RESUME_GAP_FRAC = 0.75;  // 1/2 → 1/3 時舊的間隔是新的 0.67

    public static final class Input {
        public long nowMs;
        public boolean userPaused;
        /** false＝補幀需要的資源壞了（永久）。 */
        public boolean resourcesOk = true;
        /** 主機說它停用了向量。 */
        public boolean hostOff;
        /** 這一張有主機的向量。 */
        public boolean gotVector;
        public double realGapMs;
        public double expectedGapMs;
        /** 10 秒窗的編號；變了才看 {@link #windowBad}。 */
        public int windowId;
        /** 剛結束的那一窗超標的原因；沒有超標是 None。 */
        public Reason windowBad = Reason.None;
        /** 渲染器目前要補的倍率（三倍降級後是 2）。 */
        public int playRatio = 2;
    }

    public static final class Output {
        public boolean interpolate;
        /** 主機要送的幀率：1＝全幀、2＝1/2、3＝1/3。 */
        public int hostRatio = 1;
        /** 這一步換了狀態。 */
        public boolean changed;
        /** 要告訴使用者的原因；None＝不提示。 */
        public Reason notify = Reason.None;
    }

    public static final class Machine {
        private State state = State.NotPlanned;
        private Reason reason = Reason.None;
        private Reason permanentReason = Reason.None;
        private boolean lastUserPaused;
        private boolean started;
        private long lastMs;
        private long waitedMs;
        private int halfRatio = 2;
        private int playRatio = 2;
        private boolean pausedFromHalf;
        private int framesInState;
        private int goodFrames;
        private int lastWindowId;
        private int badCount;
        private boolean pendingChanged;
        private Reason pendingNotify = Reason.None;
        private int notified;
        private final Output out = new Output();

        /** 協商有結果之後呼叫一次。negotiated＝false 時整場都是 NotPlanned。 */
        public void begin(boolean negotiated) {
            state = negotiated ? State.Waiting : State.NotPlanned;
            reason = Reason.None;
            permanentReason = Reason.None;
            lastUserPaused = false;
            started = false;
            lastMs = 0;
            waitedMs = 0;
            halfRatio = 2;
            pausedFromHalf = false;
            framesInState = 0;
            goodFrames = 0;
            lastWindowId = 0;
            pendingChanged = false;
            pendingNotify = Reason.None;
            notified = 0;
            clearWindows();
        }

        /** 渲染器或解碼器自己判定不能補。permanent＝true 時使用者關了再開也不會恢復。結果由下一次 step() 帶出去。 */
        public void stop(Reason why, boolean permanent) {
            if (state == State.NotPlanned) {
                return;
            }
            if (permanent) {
                permanentReason = why;
            }
            // 使用者自己關掉的時候先記著，等他打開再停；半幀直通的場次不再動幀率
            if (state != State.UserPaused && state != State.StoppedFull && state != State.StoppedHalf) {
                enter(State.StoppedFull, why);
            }
        }

        /** 主機幀率改了：之前算到一半的壞窗不能跟新的幀率混在一起算。 */
        public void clearWindows() {
            badCount = 0;
        }

        public State state() {
            return state;
        }

        public Reason reason() {
            return reason;
        }

        /** 每張真實畫面呼叫一次。回傳的物件重複使用，下一次呼叫就會被改掉。 */
        public Output step(Input in) {
            if (!started) {
                started = true;
                lastMs = in.nowMs;
                lastWindowId = in.windowId;
            }
            if (state != State.NotPlanned) {
                advance(in);
            }
            out.changed = pendingChanged;
            out.notify = pendingNotify;
            pendingChanged = false;
            pendingNotify = Reason.None;
            fillOutput();
            return out;
        }

        private void advance(Input in) {
            final long dt = Math.max(0, Math.min(MAX_STEP_MS, in.nowMs - lastMs));
            lastMs = in.nowMs;
            playRatio = in.playRatio >= 3 ? 3 : 2;
            final boolean windowClosed = in.windowId != lastWindowId;
            lastWindowId = in.windowId;
            final Reason windowBad = windowClosed && in.windowBad != null ? in.windowBad : Reason.None;

            if (!in.resourcesOk && permanentReason == Reason.None) {
                stop(Reason.InitFailed, true);
            }

            final boolean pausedNow = in.userPaused && !lastUserPaused;
            lastUserPaused = in.userPaused;
            if (pausedNow) {
                pausedFromHalf = state == State.StoppedHalf;
                enter(State.UserPaused, Reason.UserPaused);
                return;
            }

            framesInState++;
            waitedMs += dt;
            switch (state) {
                case Waiting:
                    if (in.hostOff) {
                        enter(State.StoppedFull, Reason.HostBusy);
                    } else if (in.gotVector) {
                        enter(State.Running, Reason.None);
                    } else if (timedOut()) {
                        enter(State.StoppedFull, Reason.NoVectors);
                    }
                    break;
                case Resuming:
                    if (in.hostOff) {
                        enter(State.StoppedFull, Reason.HostBusy);
                        break;
                    }
                    // 舊主機改回半幀之前也附向量，太早開始補會有一小段張數加倍
                    if (in.gotVector && in.realGapMs >= RESUME_GAP_FRAC * in.expectedGapMs) {
                        goodFrames++;
                    } else {
                        goodFrames = 0;
                    }
                    if (goodFrames >= RESUME_FRAMES) {
                        enter(State.Running, Reason.None);
                    } else if (timedOut()) {
                        enter(State.StoppedFull, Reason.NoVectors);
                    }
                    break;
                case Running:
                    if (in.hostOff) {
                        enter(State.StoppedFull, Reason.HostBusy);
                    } else if (windowClosed && badTwice(windowBad)) {
                        halfRatio = playRatio;
                        // 補幀本身太慢或沒資料：全幀就好；整條路徑都慢時先停補看一窗，再決定全幀還是半幀
                        enter(windowBad == Reason.RenderSlow ? State.Observing : State.StoppedFull, windowBad);
                    }
                    break;
                case Observing:
                    // 進來的時候剛好換窗，所以下一次換窗就是第一個完整的窗
                    if (windowClosed) {
                        if (windowBad == Reason.RenderSlow) {
                            enter(State.StoppedHalf, Reason.CannotKeepUp);
                        } else {
                            enter(State.StoppedFull, Reason.RenderSlow);
                        }
                    }
                    break;
                case StoppedFull:
                    if (windowClosed && badTwice(windowBad == Reason.RenderSlow ? windowBad : Reason.None)) {
                        halfRatio = 2;
                        enter(State.StoppedHalf, Reason.CannotKeepUp);
                    }
                    break;
                case UserPaused:
                    if (!in.userPaused) {
                        if (permanentReason != Reason.None && pausedFromHalf) {
                            enter(State.StoppedHalf, Reason.CannotKeepUp);
                        } else if (permanentReason != Reason.None) {
                            enter(State.StoppedFull, permanentReason);
                        } else {
                            enter(State.Resuming, Reason.None);
                        }
                    }
                    break;
                case StoppedHalf:
                default:
                    break;
            }
        }

        private boolean timedOut() {
            return (waitedMs >= WAIT_MS && framesInState >= WAIT_FRAMES) || waitedMs >= WAIT_MAX_MS;
        }

        /** 連續兩個壞窗（原因不必一樣，照最後一窗的處理）。 */
        private boolean badTwice(Reason windowBad) {
            badCount = windowBad != Reason.None ? badCount + 1 : 0;
            return badCount >= BAD_WINDOWS;
        }

        private void enter(State next, Reason why) {
            state = next;
            reason = why;
            framesInState = 0;
            waitedMs = 0;
            goodFrames = 0;
            clearWindows();
            pendingChanged = true;
            if (next == State.StoppedFull || next == State.StoppedHalf) {
                final int bit = 1 << why.ordinal();
                if ((notified & bit) == 0) {
                    notified |= bit;
                    pendingNotify = why;
                }
            }
        }

        private void fillOutput() {
            switch (state) {
                case Waiting:
                case Running:
                    out.interpolate = true;
                    out.hostRatio = playRatio;
                    break;
                case Resuming:
                    out.interpolate = false;
                    out.hostRatio = playRatio;
                    break;
                case Observing:
                case StoppedHalf:
                    out.interpolate = false;
                    out.hostRatio = halfRatio;
                    break;
                case UserPaused:
                    out.interpolate = false;
                    out.hostRatio = pausedFromHalf ? halfRatio : 1;
                    break;
                case NotPlanned:
                case StoppedFull:
                default:
                    out.interpolate = false;
                    out.hostRatio = 1;
                    break;
            }
        }
    }

    private FrucSession() {
    }
}
