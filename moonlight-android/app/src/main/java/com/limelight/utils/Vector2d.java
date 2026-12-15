package com.limelight.utils;

public class Vector2d {
    private float x;
    private float y;
    private double magnitude;
    
    // §REVIEW-1215 R042：已知 ZERO 的 setter 是公開的，任何呼叫端都能改掉這個共用常數；
    // 不改成不可變是因為 getNormalized 以外的算式都靠 initialize()，改 API 的影響範圍比這個風險大。
    public static final Vector2d ZERO = new Vector2d();
    
    public Vector2d() {
        initialize(0, 0);
    }
    
    public void initialize(float x, float y) {
        this.x = x;
        this.y = y;
        this.magnitude = Math.sqrt(Math.pow(x, 2) + Math.pow(y, 2));
    }
    
    public double getMagnitude() {
        return magnitude;
    }
    
    public void getNormalized(Vector2d vector) {
        // §REVIEW-1215 R042：零向量（含 Vector2d.ZERO、new Vector2d()）除以 0 會得到 NaN，
        // 呼叫端再拿去算位置就會整段變成 NaN。長度 0 時直接輸出零向量。
        if (magnitude == 0.0) {
            vector.initialize(0, 0);
            return;
        }
        vector.initialize((float)(x / magnitude), (float)(y / magnitude));
    }
    
    public void scalarMultiply(double factor) {
        initialize((float)(x * factor), (float)(y * factor));
    }
    
    public void setX(float x) {
        initialize(x, this.y);
    }
    
    public void setY(float y) {
        initialize(this.x, y);
    }
    
    public float getX() {
        return x;
    }
    
    public float getY() {
        return y;
    }
}
