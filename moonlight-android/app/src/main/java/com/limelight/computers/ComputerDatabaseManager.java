package com.limelight.computers;

import java.io.ByteArrayInputStream;
import java.security.cert.CertificateEncodingException;
import java.security.cert.CertificateException;
import java.security.cert.CertificateFactory;
import java.security.cert.X509Certificate;
import java.util.ArrayList;
import java.util.LinkedList;
import java.util.List;
import java.util.Locale;

import com.limelight.LimeLog;
import com.limelight.nvstream.http.ComputerDetails;
import com.limelight.nvstream.http.NvHTTP;

import android.content.ContentValues;
import android.content.Context;
import android.database.Cursor;
import android.database.sqlite.SQLiteDatabase;
import android.database.sqlite.SQLiteException;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

public class ComputerDatabaseManager {
    private static final String COMPUTER_DB_NAME = "computers4.db";
    private static final String COMPUTER_TABLE_NAME = "Computers";
    private static final String COMPUTER_UUID_COLUMN_NAME = "UUID";
    private static final String COMPUTER_NAME_COLUMN_NAME = "ComputerName";
    private static final String ADDRESSES_COLUMN_NAME = "Addresses";
    private interface AddressFields {
        String LOCAL = "local";
        String REMOTE = "remote";
        String MANUAL = "manual";
        String IPv6 = "ipv6";
        String LAN = "lan";

        String ADDRESS = "address";
        String PORT = "port";
    }

    private static final String MAC_ADDRESS_COLUMN_NAME = "MacAddress";
    private static final String SERVER_CERT_COLUMN_NAME = "ServerCert";

    private SQLiteDatabase computerDb;

    public ComputerDatabaseManager(Context c) {
        try {
            // Create or open an existing DB
            computerDb = c.openOrCreateDatabase(COMPUTER_DB_NAME, 0, null);
        } catch (SQLiteException e) {
            // Delete the DB and try again
            c.deleteDatabase(COMPUTER_DB_NAME);
            computerDb = c.openOrCreateDatabase(COMPUTER_DB_NAME, 0, null);
        }
        initializeDb(c);
    }

    public void close() {
        computerDb.close();
    }

    private void initializeDb(Context c) {
        // Create tables if they aren't already there
        computerDb.execSQL(String.format((Locale)null,
                "CREATE TABLE IF NOT EXISTS %s(%s TEXT PRIMARY KEY, %s TEXT NOT NULL, %s TEXT NOT NULL, %s TEXT, %s TEXT)",
                COMPUTER_TABLE_NAME, COMPUTER_UUID_COLUMN_NAME, COMPUTER_NAME_COLUMN_NAME,
                ADDRESSES_COLUMN_NAME, MAC_ADDRESS_COLUMN_NAME, SERVER_CERT_COLUMN_NAME));

        // Move all computers from the old DB (if any) to the new one
        // §REVIEW-1104：每一代舊資料庫各自 try/catch，讀到壞資料不會讓初始化整個失敗；成功寫進新庫後才刪舊庫
        // §REVIEW-1215 R038：不修——舊庫有壞列或寫入失敗時仍照刪；保留舊庫會讓每次開庫都用舊資料蓋回新庫（已刪主機復活、新憑證被舊的蓋掉）。
        try {
            for (ComputerDetails computer : LegacyDatabaseReader.migrateAllComputers(c)) {
                updateComputer(computer);
            }
            LegacyDatabaseReader.deleteDatabase(c);
        } catch (Exception e) {
            e.printStackTrace();
        }
        try {
            for (ComputerDetails computer : LegacyDatabaseReader2.migrateAllComputers(c)) {
                updateComputer(computer);
            }
            LegacyDatabaseReader2.deleteDatabase(c);
        } catch (Exception e) {
            e.printStackTrace();
        }
        try {
            for (ComputerDetails computer : LegacyDatabaseReader3.migrateAllComputers(c)) {
                updateComputer(computer);
            }
            LegacyDatabaseReader3.deleteDatabase(c);
        } catch (Exception e) {
            e.printStackTrace();
        }
    }

    public void deleteComputer(ComputerDetails details) {
        computerDb.delete(COMPUTER_TABLE_NAME, COMPUTER_UUID_COLUMN_NAME+"=?", new String[]{details.uuid});
    }

    public static JSONObject tupleToJson(ComputerDetails.AddressTuple tuple) throws JSONException {
        if (tuple == null) {
            return null;
        }

        JSONObject json = new JSONObject();
        json.put(AddressFields.ADDRESS, tuple.address);
        json.put(AddressFields.PORT, tuple.port);

        return json;
    }

    // §REVIEW-1215 R038：缺欄位、型別錯、address 空或 port 超出 1–65535 都只回 null，不能再把 JSONException／IllegalArgumentException 升級成 RuntimeException 讓整張表查詢失敗。
    public static ComputerDetails.AddressTuple tupleFromJson(JSONObject json, String name) throws JSONException {
        if (json == null || !json.has(name) || json.isNull(name)) {
            return null;
        }

        JSONObject address = json.optJSONObject(name);
        if (address == null || address.isNull(AddressFields.ADDRESS) || address.isNull(AddressFields.PORT)) {
            return null;
        }
        String addressStr = address.optString(AddressFields.ADDRESS, "");
        int port = address.optInt(AddressFields.PORT, -1);
        if (addressStr.isEmpty() || port <= 0 || port > 65535) {
            return null;
        }
        try {
            return new ComputerDetails.AddressTuple(addressStr, port);
        } catch (IllegalArgumentException e) {
            return null;
        }
    }

    private static JSONArray lanTuplesToJson(List<ComputerDetails.AddressTuple> tuples) throws JSONException {
        JSONArray array = new JSONArray();
        if (tuples == null) {
            return array;
        }
        int count = 0;
        for (int i = 0; i < tuples.size() && count < 16; i++) {
            ComputerDetails.AddressTuple tuple = tuples.get(i);
            if (tuple == null || !ComputerDetails.isPrivateLanIpv4(tuple.address)) {
                continue;
            }
            JSONObject item = tupleToJson(tuple);
            if (item == null) {
                continue;
            }
            array.put(item);
            count++;
        }
        return array;
    }

    // §LAN-PREF：單筆壞掉就跳過。舊資料沒有這個欄位時，下一輪輪詢會再拿到。
    private static List<ComputerDetails.AddressTuple> lanTuplesFromJson(JSONObject addresses) {
        ArrayList<ComputerDetails.AddressTuple> list = new ArrayList<ComputerDetails.AddressTuple>();
        if (addresses == null || !addresses.has(AddressFields.LAN) || addresses.isNull(AddressFields.LAN)) {
            return list;
        }
        JSONArray array = addresses.optJSONArray(AddressFields.LAN);
        if (array == null) {
            return list;
        }
        int count = Math.min(array.length(), 16);
        for (int i = 0; i < count; i++) {
            JSONObject item = array.optJSONObject(i);
            if (item == null) {
                continue;
            }
            try {
                String address = item.getString(AddressFields.ADDRESS);
                int port = item.getInt(AddressFields.PORT);
                if (!ComputerDetails.isPrivateLanIpv4(address) || port <= 0 || port > 65535) {
                    continue;
                }
                list.add(new ComputerDetails.AddressTuple(address, port));
            } catch (RuntimeException | JSONException ignored) {
            }
        }
        return list;
    }

    public boolean updateComputer(ComputerDetails details) {
        ContentValues values = new ContentValues();
        values.put(COMPUTER_UUID_COLUMN_NAME, details.uuid);
        values.put(COMPUTER_NAME_COLUMN_NAME, details.name);

        try {
            JSONObject addresses = new JSONObject();
            addresses.put(AddressFields.LOCAL, tupleToJson(details.localAddress));
            addresses.put(AddressFields.REMOTE, tupleToJson(details.remoteAddress));
            addresses.put(AddressFields.MANUAL, tupleToJson(details.manualAddress));
            addresses.put(AddressFields.IPv6, tupleToJson(details.ipv6Address));
            addresses.put(AddressFields.LAN, lanTuplesToJson(details.lanAddresses));
            values.put(ADDRESSES_COLUMN_NAME, addresses.toString());
        } catch (JSONException e) {
            throw new RuntimeException(e);
        }

        values.put(MAC_ADDRESS_COLUMN_NAME, details.macAddress);
        try {
            if (details.serverCert != null) {
                values.put(SERVER_CERT_COLUMN_NAME, details.serverCert.getEncoded());
            }
            else {
                values.put(SERVER_CERT_COLUMN_NAME, (byte[])null);
            }
        } catch (CertificateEncodingException e) {
            values.put(SERVER_CERT_COLUMN_NAME, (byte[])null);
            e.printStackTrace();
        }
        return -1 != computerDb.insertWithOnConflict(COMPUTER_TABLE_NAME, null, values, SQLiteDatabase.CONFLICT_REPLACE);
    }

    private ComputerDetails getComputerFromCursor(Cursor c) {
        ComputerDetails details = new ComputerDetails();

        details.uuid = c.getString(0);
        details.name = c.getString(1);
        try {
            String addressesJson = c.getString(2);
            if (addressesJson != null) {
                JSONObject addresses = new JSONObject(addressesJson);
                details.localAddress = tupleFromJson(addresses, AddressFields.LOCAL);
                details.remoteAddress = tupleFromJson(addresses, AddressFields.REMOTE);
                details.manualAddress = tupleFromJson(addresses, AddressFields.MANUAL);
                details.ipv6Address = tupleFromJson(addresses, AddressFields.IPv6);
                details.lanAddresses = lanTuplesFromJson(addresses);
            }
        } catch (JSONException e) {
            // §REVIEW-1215 R038：整欄 JSON 壞掉時保留 uuid／名稱／MAC／憑證，位址留空，不升級成 RuntimeException。
            LimeLog.warning("DB: Corrupted address JSON for " + details.name);
        }

        // External port is persisted in the remote address field
        if (details.remoteAddress != null) {
            details.externalPort = details.remoteAddress.port;
        }
        else {
            details.externalPort = NvHTTP.DEFAULT_HTTP_PORT;
        }

        details.macAddress = c.getString(3);

        try {
            byte[] derCertData = c.getBlob(4);

            if (derCertData != null) {
                details.serverCert = (X509Certificate) CertificateFactory.getInstance("X.509")
                        .generateCertificate(new ByteArrayInputStream(derCertData));
            }
        } catch (CertificateException e) {
            e.printStackTrace();
        }

        // This signifies we don't have dynamic state (like pair state)
        details.state = ComputerDetails.State.UNKNOWN;

        return details;
    }

    public List<ComputerDetails> getAllComputers() {
        try (final Cursor c = computerDb.rawQuery("SELECT * FROM "+COMPUTER_TABLE_NAME, null)) {
            LinkedList<ComputerDetails> computerList = new LinkedList<>();
            while (c.moveToNext()) {
                try {
                    computerList.add(getComputerFromCursor(c));
                } catch (RuntimeException e) {
                    // §REVIEW-1215 R038：逐列容錯，一列壞資料只跳過該列，不讓服務啟動或輪詢整表失敗。
                    LimeLog.warning("DB: Skipping corrupted computer row: " + e);
                }
            }
            return computerList;
        }
    }

    /**
     * Get a computer by name
     * NOTE: It is perfectly valid for multiple computers to have the same name,
     * this function will only return the first one it finds.
     * Consider using getComputerByUUID instead.
     * @param name The name of the computer
     * @see ComputerDatabaseManager#getComputerByUUID(String) for alternative.
     * @return The computer details, or null if no computer with that name exists
     */
    public ComputerDetails getComputerByName(String name) {
        try (final Cursor c = computerDb.query(
                COMPUTER_TABLE_NAME, null, COMPUTER_NAME_COLUMN_NAME+"=?",
                new String[]{ name }, null, null, null)
        ) {
            if (!c.moveToFirst()) {
                // No matching computer
                return null;
            }

            try {
                return getComputerFromCursor(c);
            } catch (RuntimeException e) {
                // §REVIEW-1215 R038：同 getAllComputers 的逐列容錯，單筆壞列視為查無資料。
                LimeLog.warning("DB: Skipping corrupted computer row: " + e);
                return null;
            }
        }
    }

    /**
     * Get a computer by UUID
     * @param uuid The UUID of the computer
     * @see ComputerDatabaseManager#getComputerByName(String) for alternative.
     * @return The computer details, or null if no computer with that UUID exists
     */
    public ComputerDetails getComputerByUUID(String uuid) {
        try (final Cursor c = computerDb.query(
                COMPUTER_TABLE_NAME, null, COMPUTER_UUID_COLUMN_NAME+"=?",
                new String[]{ uuid }, null, null, null)
        ) {
            if (!c.moveToFirst()) {
                // No matching computer
                return null;
            }

            try {
                return getComputerFromCursor(c);
            } catch (RuntimeException e) {
                // §REVIEW-1215 R038：同 getAllComputers 的逐列容錯，單筆壞列視為查無資料。
                LimeLog.warning("DB: Skipping corrupted computer row: " + e);
                return null;
            }
        }
    }
}
