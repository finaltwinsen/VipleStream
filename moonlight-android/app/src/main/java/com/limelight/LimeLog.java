package com.limelight;

import java.io.IOException;
import java.util.logging.FileHandler;
import java.util.logging.Logger;

public class LimeLog {
    private static final Logger LOGGER = Logger.getLogger(LimeLog.class.getName());
    private static FileHandler fileHandler;

    public static void info(String msg) {
        LOGGER.info(msg);
    }
    
    public static void warning(String msg) {
        LOGGER.warning(msg);
    }
    
    public static void severe(String msg) {
        LOGGER.severe(msg);
    }
    
    public static synchronized void setFileHandler(String fileName) throws IOException {
        // §REVIEW-1215 R035：FileHandler 只加不減，重複呼叫會疊加多個 handler 重複寫檔並佔住檔案鎖；先移除並關閉舊的再掛新的。
        if (fileHandler != null) {
            LOGGER.removeHandler(fileHandler);
            fileHandler.close();
            fileHandler = null;
        }
        fileHandler = new FileHandler(fileName);
        LOGGER.addHandler(fileHandler);
    }
}
