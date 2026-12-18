/*
 =========================================
   APPLE RETAIL MANAGEMENT SYSTEM
   C++ HTTP Server + Neon PostgreSQL + HTML UI
 =========================================
*/
#include "httplib.h"
#include <libpq-fe.h>
#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

using namespace std;

// ============================================================
//  CONFIG & DATA TYPES
// ============================================================

const int MAX_PRICE = 100000;
const int MAX_STOCK = 100000;
const int MAX_CART_LINES = 100;

// Safe placeholder for GitHub — real URL is passed via DATABASE_URL at runtime
const char* envPass = getenv("ADMIN_PASSWORD");
const string ADMIN_PASSWORD = (envPass && envPass[0] != '\0') ? envPass : "apple123";

const string DEFAULT_NEON_URL =
    "postgresql://neondb_owner:YOUR_PASSWORD@ep-green-night-biiliprx-pooler.c-5.ap-southeast-1.aws.neon.tech/neondb?sslmode=require";

PGconn* dbConn = nullptr;
mutex dbMutex;

struct CartItem {
    string type;
    string table;
    string id;
    int idNum;
    string model;
    int price;
    int qty;
};

struct CatalogQuery {
    string search;
    string category;
    bool hasMinPrice = false;
    int minPrice = 0;
    bool hasMaxPrice = false;
    int maxPrice = 0;
    string sort = "default";
};

// ============================================================
//  HELPERS
// ============================================================

string jsonEscape(const string& s) {
    string out;
    for (char c : s) {
        if (c == '"')       out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else                out += c;
    }
    return out;
}

bool parseNonNegInt(const string& s, int& out) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (!isdigit(c)) return false;
    }
    try {
        long long val = stoll(s);
        if (val > INT_MAX) return false;
        out = static_cast<int>(val);
        return true;
    } catch (...) {
        return false;
    }
}

string buildLikePattern(const string& raw) {
    size_t start = raw.find_first_not_of(" \t\r\n");
    if (start == string::npos) return "";
    size_t end = raw.find_last_not_of(" \t\r\n");
    string trimmed = raw.substr(start, end - start + 1);

    string out = "%";
    for (char c : trimmed) {
        if (c == '_') {
            // Normalize underscores so spaces match underscore-stored names (e.g., "iPhone 16" -> "iPhone_16_Pro")
            out += ' ';
        } else if (c == '\\' || c == '%') {
            out += '\\';
            out += c;
        } else {
            out += c;
        }
    }
    out += '%';
    return out;
}

bool execSQL(const string& query) {
    PGresult* res = PQexec(dbConn, query.c_str());
    bool ok = (PQresultStatus(res) == PGRES_COMMAND_OK);
    if (!ok) cerr << " [DB ERROR] " << PQerrorMessage(dbConn) << endl;
    PQclear(res);
    return ok;
}

void rollbackTx() {
    PGresult* res = PQexec(dbConn, "ROLLBACK;");
    PQclear(res);
}

void computeDiscount(long long subtotal, int totalQty, long long& disc, string& discMsg) {
    if (subtotal >= 5000) {
        disc = subtotal * 15 / 100;
        discMsg = "15% (Order >= $5000)";
    } else if (subtotal >= 2000) {
        disc = subtotal * 10 / 100;
        discMsg = "10% (Order >= $2000)";
    } else if (totalQty >= 3) {
        disc = subtotal * 5 / 100;
        discMsg = "5% (Qty >= 3)";
    } else {
        disc = 0;
        discMsg = "None";
    }
}

string getTableName(const string& type) {
    if (type == "iphone")  return "iphones";
    if (type == "laptop")  return "laptops";
    if (type == "airpods") return "airpods";
    return "";
}

// Parses "type:id:qty,type:id:qty" into a deduplicated vector<CartItem>
bool parseCartItems(const string& raw, vector<CartItem>& cart, string& errMsg) {
    cart.clear();
    if (raw.empty()) {
        errMsg = "Cart is empty";
        return false;
    }

    stringstream ss(raw);
    string entry;
    while (getline(ss, entry, ',')) {
        if (entry.empty()) continue;

        stringstream partStream(entry);
        string typeStr, idStr, qtyStr, extra;
        if (!getline(partStream, typeStr, ':') ||
            !getline(partStream, idStr, ':') ||
            !getline(partStream, qtyStr, ':') ||
            getline(partStream, extra, ':')) {
            errMsg = "Invalid cart item format";
            return false;
        }

        string table = getTableName(typeStr);
        int idNum = 0, qty = 0;
        if (table.empty() || !parseNonNegInt(idStr, idNum) || idNum <= 0 ||
            !parseNonNegInt(qtyStr, qty) || qty <= 0 || qty > MAX_STOCK) {
            errMsg = "Invalid product category, ID, or quantity";
            return false;
        }

        string normId = to_string(idNum);
        bool merged = false;
        for (CartItem& existing : cart) {
            if (existing.type == typeStr && existing.id == normId) {
                if (existing.qty > MAX_STOCK - qty) {
                    errMsg = "Quantity exceeds maximum allowed limit";
                    return false;
                }
                existing.qty += qty;
                merged = true;
                break;
            }
        }

        if (!merged) {
            if (static_cast<int>(cart.size()) >= MAX_CART_LINES) {
                errMsg = "Too many distinct items in cart";
                return false;
            }
            CartItem item;
            item.type = typeStr;
            item.table = table;
            item.id = normId;
            item.idNum = idNum;
            item.price = 0;
            item.qty = qty;
            cart.push_back(item);
        }
    }

    if (cart.empty()) {
        errMsg = "Cart is empty";
        return false;
    }

    // Lock rows in deterministic order to avoid deadlocks across concurrent sessions
    sort(cart.begin(), cart.end(), [](const CartItem& a, const CartItem& b) {
        if (a.type != b.type) return a.type < b.type;
        return a.idNum < b.idNum;
    });

    return true;
}

// ============================================================
//  DATABASE CONNECTION & CATALOG QUERY
// ============================================================

void connectDB() {
    const char* envUrl = getenv("DATABASE_URL");
    string connStr = (envUrl && envUrl[0] != '\0') ? envUrl : DEFAULT_NEON_URL;

    cout << " Connecting to Neon PostgreSQL..." << endl;
    dbConn = PQconnectdb(connStr.c_str());

    if (PQstatus(dbConn) != CONNECTION_OK) {
        cerr << " [FATAL] Neon connection failed: " << PQerrorMessage(dbConn) << endl;
        PQfinish(dbConn);
        exit(1);
    }

    const char* initTables = R"SQL(
        CREATE TABLE IF NOT EXISTS iphones (
            id INT PRIMARY KEY,
            model TEXT NOT NULL,
            chip TEXT NOT NULL,
            storage TEXT NOT NULL,
            color TEXT NOT NULL,
            price INT NOT NULL,
            stock INT NOT NULL
        );
        CREATE TABLE IF NOT EXISTS laptops (
            id INT PRIMARY KEY,
            model TEXT NOT NULL,
            chip TEXT NOT NULL,
            ram TEXT NOT NULL,
            storage TEXT NOT NULL,
            price INT NOT NULL,
            stock INT NOT NULL
        );
        CREATE TABLE IF NOT EXISTS airpods (
            id INT PRIMARY KEY,
            model TEXT NOT NULL,
            generation TEXT NOT NULL,
            feature TEXT NOT NULL,
            battery INT NOT NULL,
            price INT NOT NULL,
            stock INT NOT NULL
        );
    )SQL";

    if (!execSQL(initTables)) {
        PQfinish(dbConn);
        exit(1);
    }
    cout << " [OK] Connected to Neon!" << endl;
}

string buildCatalogJSON(const CatalogQuery& query, bool& ok) {
    ok = false;

    string sql = R"SQL(
        SELECT type, id, model, chip, spec1, spec2, spec3, battery, price, stock
        FROM (
            SELECT 'iphone' AS type, id, model, chip, chip AS spec1, storage AS spec2, color AS spec3, 0 AS battery, price, stock
            FROM iphones
            UNION ALL
            SELECT 'laptop' AS type, id, model, chip, chip AS spec1, ram AS spec2, storage AS spec3, 0 AS battery, price, stock
            FROM laptops
            UNION ALL
            SELECT 'airpods' AS type, id, model, '' AS chip, generation AS spec1, feature AS spec2, '' AS spec3, battery, price, stock
            FROM airpods
        ) AS catalog
        WHERE 1=1
    )SQL";

    vector<string> paramVals;

    if (!query.category.empty() && query.category != "all") {
        paramVals.push_back(query.category);
        sql += " AND type = $" + to_string(paramVals.size());
    }

    string likePat = buildLikePattern(query.search);
    if (!likePat.empty()) {
        paramVals.push_back(likePat);
        string p = "$" + to_string(paramVals.size());
        // Matches model or chip via ILIKE; for AirPods (which have no chip column), also matches generation/feature
        sql += " AND (REPLACE(model, '_', ' ') ILIKE " + p + " ESCAPE '\\'"
               " OR REPLACE(chip, '_', ' ') ILIKE " + p + " ESCAPE '\\'"
               " OR (type = 'airpods' AND (REPLACE(spec1, '_', ' ') ILIKE " + p + " ESCAPE '\\'"
               " OR REPLACE(spec2, '_', ' ') ILIKE " + p + " ESCAPE '\\')))";
    }

    if (query.hasMinPrice) {
        paramVals.push_back(to_string(query.minPrice));
        sql += " AND price >= $" + to_string(paramVals.size()) + "::int";
    }

    if (query.hasMaxPrice) {
        paramVals.push_back(to_string(query.maxPrice));
        sql += " AND price <= $" + to_string(paramVals.size()) + "::int";
    }

    // Strict whitelist for ORDER BY
    string orderBy = " ORDER BY CASE type WHEN 'iphone' THEN 1 WHEN 'laptop' THEN 2 ELSE 3 END, id ASC;";
    if (query.sort == "price_asc") {
        orderBy = " ORDER BY price ASC, CASE type WHEN 'iphone' THEN 1 WHEN 'laptop' THEN 2 ELSE 3 END, id ASC;";
    } else if (query.sort == "price_desc") {
        orderBy = " ORDER BY price DESC, CASE type WHEN 'iphone' THEN 1 WHEN 'laptop' THEN 2 ELSE 3 END, id ASC;";
    } else if (query.sort == "stock_asc") {
        orderBy = " ORDER BY stock ASC, CASE type WHEN 'iphone' THEN 1 WHEN 'laptop' THEN 2 ELSE 3 END, id ASC;";
    } else if (query.sort == "stock_desc") {
        orderBy = " ORDER BY stock DESC, CASE type WHEN 'iphone' THEN 1 WHEN 'laptop' THEN 2 ELSE 3 END, id ASC;";
    }
    sql += orderBy;

    vector<const char*> paramPtrs;
    paramPtrs.reserve(paramVals.size());
    for (const string& val : paramVals) paramPtrs.push_back(val.c_str());

    PGresult* res = nullptr;
    {
        lock_guard<mutex> lock(dbMutex);
        res = PQexecParams(
            dbConn,
            sql.c_str(),
            static_cast<int>(paramPtrs.size()),
            nullptr,
            paramPtrs.empty() ? nullptr : paramPtrs.data(),
            nullptr,
            nullptr,
            0
        );
    }

    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        cerr << " [DB ERROR] Catalog query failed: " << PQerrorMessage(dbConn) << endl;
        PQclear(res);
        return "";
    }

    ostringstream iphonesOut, laptopsOut, airpodsOut, itemsOut;
    int iphoneCount = 0, laptopCount = 0, airpodsCount = 0;

    int rows = PQntuples(res);
    for (int i = 0; i < rows; i++) {
        string type    = PQgetvalue(res, i, 0);
        string id      = PQgetvalue(res, i, 1);
        string model   = PQgetvalue(res, i, 2);
        string spec1   = PQgetvalue(res, i, 4);
        string spec2   = PQgetvalue(res, i, 5);
        string spec3   = PQgetvalue(res, i, 6);
        string battery = PQgetvalue(res, i, 7);
        string price   = PQgetvalue(res, i, 8);
        string stock   = PQgetvalue(res, i, 9);

        if (i > 0) itemsOut << ",";

        if (type == "iphone") {
            ostringstream obj;
            obj << "{\"id\":" << id
                << ",\"model\":\"" << jsonEscape(model) << "\""
                << ",\"chip\":\"" << jsonEscape(spec1) << "\""
                << ",\"storage\":\"" << jsonEscape(spec2) << "\""
                << ",\"color\":\"" << jsonEscape(spec3) << "\""
                << ",\"price\":" << price
                << ",\"stock\":" << stock << "}";
            if (iphoneCount++ > 0) iphonesOut << ",";
            iphonesOut << obj.str();

            itemsOut << "{\"type\":\"iphone\",\"id\":" << id
                     << ",\"model\":\"" << jsonEscape(model) << "\""
                     << ",\"chip\":\"" << jsonEscape(spec1) << "\""
                     << ",\"storage\":\"" << jsonEscape(spec2) << "\""
                     << ",\"color\":\"" << jsonEscape(spec3) << "\""
                     << ",\"price\":" << price
                     << ",\"stock\":" << stock << "}";
        } else if (type == "laptop") {
            ostringstream obj;
            obj << "{\"id\":" << id
                << ",\"model\":\"" << jsonEscape(model) << "\""
                << ",\"chip\":\"" << jsonEscape(spec1) << "\""
                << ",\"ram\":\"" << jsonEscape(spec2) << "\""
                << ",\"storage\":\"" << jsonEscape(spec3) << "\""
                << ",\"price\":" << price
                << ",\"stock\":" << stock << "}";
            if (laptopCount++ > 0) laptopsOut << ",";
            laptopsOut << obj.str();

            itemsOut << "{\"type\":\"laptop\",\"id\":" << id
                     << ",\"model\":\"" << jsonEscape(model) << "\""
                     << ",\"chip\":\"" << jsonEscape(spec1) << "\""
                     << ",\"ram\":\"" << jsonEscape(spec2) << "\""
                     << ",\"storage\":\"" << jsonEscape(spec3) << "\""
                     << ",\"price\":" << price
                     << ",\"stock\":" << stock << "}";
        } else if (type == "airpods") {
            ostringstream obj;
            obj << "{\"id\":" << id
                << ",\"model\":\"" << jsonEscape(model) << "\""
                << ",\"generation\":\"" << jsonEscape(spec1) << "\""
                << ",\"feature\":\"" << jsonEscape(spec2) << "\""
                << ",\"battery\":" << battery
                << ",\"price\":" << price
                << ",\"stock\":" << stock << "}";
            if (airpodsCount++ > 0) airpodsOut << ",";
            airpodsOut << obj.str();

            itemsOut << "{\"type\":\"airpods\",\"id\":" << id
                     << ",\"model\":\"" << jsonEscape(model) << "\""
                     << ",\"generation\":\"" << jsonEscape(spec1) << "\""
                     << ",\"feature\":\"" << jsonEscape(spec2) << "\""
                     << ",\"battery\":" << battery
                     << ",\"price\":" << price
                     << ",\"stock\":" << stock << "}";
        }
    }

    PQclear(res);
    ok = true;

    ostringstream out;
    out << "{\"iphones\":[" << iphonesOut.str() << "]"
        << ",\"laptops\":[" << laptopsOut.str() << "]"
        << ",\"airpods\":[" << airpodsOut.str() << "]"
        << ",\"items\":[" << itemsOut.str() << "]}";
    return out.str();
}

// ============================================================
//  MAIN HTTP SERVER
// ============================================================

int main() {
    connectDB();

    httplib::Server svr;

    // Serve index.html
    svr.Get("/", [](const httplib::Request&, httplib::Response& res) {
        ifstream file("index.html");
        if (!file) {
            res.status = 404;
            res.set_content("index.html not found in working directory.", "text/plain");
            return;
        }
        stringstream buf;
        buf << file.rdbuf();
        res.set_content(buf.str(), "text/html");
    });

    // Get catalog with optional search (ILIKE), category, price range, and sort
    svr.Get("/api/catalog", [](const httplib::Request& req, httplib::Response& res) {
        CatalogQuery query;
        query.search = req.get_param_value("q");

        string rawCategory = req.get_param_value("category");
        if (!rawCategory.empty() && rawCategory != "all") {
            if (getTableName(rawCategory).empty()) {
                res.status = 400;
                res.set_content("{\"error\":\"Invalid category filter\"}", "application/json");
                return;
            }
            query.category = rawCategory;
        }

        string rawMin = req.get_param_value("minPrice");
        if (!rawMin.empty()) {
            int val = 0;
            if (!parseNonNegInt(rawMin, val)) {
                res.status = 400;
                res.set_content("{\"error\":\"Invalid minimum price\"}", "application/json");
                return;
            }
            query.hasMinPrice = true;
            query.minPrice = val;
        }

        string rawMax = req.get_param_value("maxPrice");
        if (!rawMax.empty()) {
            int val = 0;
            if (!parseNonNegInt(rawMax, val)) {
                res.status = 400;
                res.set_content("{\"error\":\"Invalid maximum price\"}", "application/json");
                return;
            }
            query.hasMaxPrice = true;
            query.maxPrice = val;
        }

        string rawSort = req.get_param_value("sort");
        if (rawSort == "price_asc" || rawSort == "price_desc" ||
            rawSort == "stock_asc" || rawSort == "stock_desc") {
            query.sort = rawSort;
        }

        bool ok = false;
        string json = buildCatalogJSON(query, ok);
        if (!ok) {
            res.status = 500;
            res.set_content("{\"error\":\"Failed to load catalog\"}", "application/json");
            return;
        }
        res.set_content(json, "application/json");
    });

    // Admin login
    svr.Post("/api/login", [](const httplib::Request& req, httplib::Response& res) {
        if (req.get_param_value("password") == ADMIN_PASSWORD) {
            res.set_content("{\"ok\":true}", "application/json");
        } else {
            res.status = 401;
            res.set_content("{\"error\":\"Invalid password\"}", "application/json");
        }
    });

    // Add product
    svr.Post("/api/add", [](const httplib::Request& req, httplib::Response& res) {
        string type  = req.get_param_value("type");
        string id    = req.get_param_value("id");
        string model = req.get_param_value("model");
        string f1    = req.get_param_value("field1");
        string f2    = req.get_param_value("field2");
        string f3    = req.get_param_value("field3");
        string bat   = req.get_param_value("battery");
        string price = req.get_param_value("price");
        string stock = req.get_param_value("stock");

        if (id.empty() || model.empty() || price.empty() || stock.empty()) {
            res.status = 400;
            res.set_content("{\"error\":\"All fields are required\"}", "application/json");
            return;
        }

        lock_guard<mutex> lock(dbMutex);
        PGresult* dbRes = nullptr;
        if (type == "iphone") {
            const char* p[7] = { id.c_str(), model.c_str(), f1.c_str(), f2.c_str(), f3.c_str(), price.c_str(), stock.c_str() };
            dbRes = PQexecParams(dbConn,
                "INSERT INTO iphones (id, model, chip, storage, color, price, stock) VALUES ($1,$2,$3,$4,$5,$6,$7);",
                7, nullptr, p, nullptr, nullptr, 0);
        } else if (type == "laptop") {
            const char* p[7] = { id.c_str(), model.c_str(), f1.c_str(), f2.c_str(), f3.c_str(), price.c_str(), stock.c_str() };
            dbRes = PQexecParams(dbConn,
                "INSERT INTO laptops (id, model, chip, ram, storage, price, stock) VALUES ($1,$2,$3,$4,$5,$6,$7);",
                7, nullptr, p, nullptr, nullptr, 0);
        } else if (type == "airpods") {
            const char* p[7] = { id.c_str(), model.c_str(), f1.c_str(), f2.c_str(), bat.c_str(), price.c_str(), stock.c_str() };
            dbRes = PQexecParams(dbConn,
                "INSERT INTO airpods (id, model, generation, feature, battery, price, stock) VALUES ($1,$2,$3,$4,$5,$6,$7);",
                7, nullptr, p, nullptr, nullptr, 0);
        } else {
            res.status = 400;
            res.set_content("{\"error\":\"Invalid category\"}", "application/json");
            return;
        }

        if (PQresultStatus(dbRes) != PGRES_COMMAND_OK) {
            string err = jsonEscape(PQerrorMessage(dbConn));
            PQclear(dbRes);
            res.status = 400;
            res.set_content("{\"error\":\"" + err + "\"}", "application/json");
            return;
        }
        PQclear(dbRes);
        res.set_content("{\"ok\":true}", "application/json");
    });

    // Update stock
    svr.Post("/api/stock", [](const httplib::Request& req, httplib::Response& res) {
        string table = getTableName(req.get_param_value("type"));
        string id    = req.get_param_value("id");
        string stock = req.get_param_value("stock");

        if (table.empty() || id.empty() || stock.empty()) {
            res.status = 400;
            res.set_content("{\"error\":\"Invalid request\"}", "application/json");
            return;
        }

        lock_guard<mutex> lock(dbMutex);
        const char* p[2] = { stock.c_str(), id.c_str() };
        string sql = "UPDATE " + table + " SET stock = $1 WHERE id = $2;";
        PGresult* dbRes = PQexecParams(dbConn, sql.c_str(), 2, nullptr, p, nullptr, nullptr, 0);

        bool ok = (PQresultStatus(dbRes) == PGRES_COMMAND_OK);
        PQclear(dbRes);
        if (!ok) {
            res.status = 500;
            res.set_content("{\"error\":\"Database update failed\"}", "application/json");
            return;
        }
        res.set_content("{\"ok\":true}", "application/json");
    });

    // Delete product
    svr.Post("/api/delete", [](const httplib::Request& req, httplib::Response& res) {
        string table = getTableName(req.get_param_value("type"));
        string id    = req.get_param_value("id");

        if (table.empty() || id.empty()) {
            res.status = 400;
            res.set_content("{\"error\":\"Invalid request\"}", "application/json");
            return;
        }

        lock_guard<mutex> lock(dbMutex);
        const char* p[1] = { id.c_str() };
        string sql = "DELETE FROM " + table + " WHERE id = $1;";
        PGresult* dbRes = PQexecParams(dbConn, sql.c_str(), 1, nullptr, p, nullptr, nullptr, 0);

        bool ok = (PQresultStatus(dbRes) == PGRES_COMMAND_OK);
        PQclear(dbRes);
        if (!ok) {
            res.status = 500;
            res.set_content("{\"error\":\"Delete failed\"}", "application/json");
            return;
        }
        res.set_content("{\"ok\":true}", "application/json");
    });

    // Multi-item cart checkout (atomic transaction with basket-wide tiered discount)
    svr.Post("/api/checkout", [](const httplib::Request& req, httplib::Response& res) {
        vector<CartItem> cart;
        string parseErr;
        if (!parseCartItems(req.get_param_value("items"), cart, parseErr)) {
            res.status = 400;
            res.set_content("{\"error\":\"" + jsonEscape(parseErr) + "\"}", "application/json");
            return;
        }

        long long subtotal = 0;
        int totalQty = 0;

        {
            lock_guard<mutex> lock(dbMutex);

            PGresult* beginRes = PQexec(dbConn, "BEGIN;");
            if (PQresultStatus(beginRes) != PGRES_COMMAND_OK) {
                PQclear(beginRes);
                res.status = 500;
                res.set_content("{\"error\":\"Failed to start transaction\"}", "application/json");
                return;
            }
            PQclear(beginRes);

            for (CartItem& item : cart) {
                const char* pSel[1] = { item.id.c_str() };
                string selSql = "SELECT model, price, stock FROM " + item.table + " WHERE id = $1 FOR UPDATE;";
                PGresult* rSel = PQexecParams(dbConn, selSql.c_str(), 1, nullptr, pSel, nullptr, nullptr, 0);

                if (PQresultStatus(rSel) != PGRES_TUPLES_OK) {
                    PQclear(rSel);
                    rollbackTx();
                    res.status = 500;
                    res.set_content("{\"error\":\"Database error while verifying cart\"}", "application/json");
                    return;
                }

                if (PQntuples(rSel) == 0) {
                    PQclear(rSel);
                    rollbackTx();
                    res.status = 404;
                    res.set_content("{\"error\":\"Product not found: " + jsonEscape(item.type + " #" + item.id) + "\"}", "application/json");
                    return;
                }

                string model = PQgetvalue(rSel, 0, 0);
                int price = 0, curStock = 0;
                bool validRow = parseNonNegInt(PQgetvalue(rSel, 0, 1), price) &&
                                parseNonNegInt(PQgetvalue(rSel, 0, 2), curStock);
                PQclear(rSel);

                if (!validRow) {
                    rollbackTx();
                    res.status = 500;
                    res.set_content("{\"error\":\"Corrupted price or stock record\"}", "application/json");
                    return;
                }

                if (curStock < item.qty) {
                    rollbackTx();
                    res.status = 400;
                    res.set_content(
                        "{\"error\":\"Insufficient stock for " + jsonEscape(model) +
                        " (only " + to_string(curStock) + " left)\"}",
                        "application/json"
                    );
                    return;
                }

                if (totalQty > INT_MAX - item.qty) {
                    rollbackTx();
                    res.status = 400;
                    res.set_content("{\"error\":\"Order quantity exceeds supported limit\"}", "application/json");
                    return;
                }

                string newStock = to_string(curStock - item.qty);
                const char* pUpd[2] = { newStock.c_str(), item.id.c_str() };
                string updSql = "UPDATE " + item.table + " SET stock = $1 WHERE id = $2;";
                PGresult* rUpd = PQexecParams(dbConn, updSql.c_str(), 2, nullptr, pUpd, nullptr, nullptr, 0);
                bool updOk = (PQresultStatus(rUpd) == PGRES_COMMAND_OK);
                PQclear(rUpd);

                if (!updOk) {
                    rollbackTx();
                    res.status = 500;
                    res.set_content("{\"error\":\"Failed to update stock\"}", "application/json");
                    return;
                }

                item.model = model;
                item.price = price;
                subtotal += static_cast<long long>(price) * item.qty;
                totalQty += item.qty;
            }

            PGresult* commitRes = PQexec(dbConn, "COMMIT;");
            bool commitOk = (PQresultStatus(commitRes) == PGRES_COMMAND_OK);
            PQclear(commitRes);

            if (!commitOk) {
                rollbackTx();
                res.status = 500;
                res.set_content("{\"error\":\"Failed to commit order\"}", "application/json");
                return;
            }
        }

        long long disc = 0;
        string discMsg;
        computeDiscount(subtotal, totalQty, disc, discMsg);
        long long total = subtotal - disc;

        ostringstream out;
        out << "{\"items\":[";
        for (size_t i = 0; i < cart.size(); i++) {
            const CartItem& it = cart[i];
            long long lineTotal = static_cast<long long>(it.price) * it.qty;
            if (i > 0) out << ",";
            out << "{\"type\":\"" << jsonEscape(it.type) << "\""
                << ",\"id\":" << it.id
                << ",\"product\":\"" << jsonEscape(it.model) << "\""
                << ",\"qty\":" << it.qty
                << ",\"unitPrice\":" << it.price
                << ",\"lineTotal\":" << lineTotal << "}";
        }
        out << "]"
            << ",\"totalQty\":" << totalQty
            << ",\"subtotal\":" << subtotal
            << ",\"discountMsg\":\"" << jsonEscape(discMsg) << "\""
            << ",\"discount\":" << disc
            << ",\"total\":" << total << "}";
        res.set_content(out.str(), "application/json");
    });

    // Legacy single-item buy endpoint (kept for API compatibility)
    svr.Post("/api/buy", [](const httplib::Request& req, httplib::Response& res) {
        string table = getTableName(req.get_param_value("type"));
        string idStr = req.get_param_value("id");
        int idNum = 0, qty = 0;

        if (table.empty() || !parseNonNegInt(idStr, idNum) || idNum <= 0 ||
            !parseNonNegInt(req.get_param_value("qty"), qty) || qty <= 0 || qty > MAX_STOCK) {
            res.status = 400;
            res.set_content("{\"error\":\"Invalid purchase request\"}", "application/json");
            return;
        }

        string normId = to_string(idNum);
        string name;
        int price = 0, curStock = 0;

        {
            lock_guard<mutex> lock(dbMutex);

            PGresult* beginRes = PQexec(dbConn, "BEGIN;");
            if (PQresultStatus(beginRes) != PGRES_COMMAND_OK) {
                PQclear(beginRes);
                res.status = 500;
                res.set_content("{\"error\":\"Failed to start transaction\"}", "application/json");
                return;
            }
            PQclear(beginRes);

            const char* pSel[1] = { normId.c_str() };
            string selSql = "SELECT model, price, stock FROM " + table + " WHERE id = $1 FOR UPDATE;";
            PGresult* rSel = PQexecParams(dbConn, selSql.c_str(), 1, nullptr, pSel, nullptr, nullptr, 0);

            if (PQresultStatus(rSel) != PGRES_TUPLES_OK || PQntuples(rSel) == 0) {
                bool notFound = (PQresultStatus(rSel) == PGRES_TUPLES_OK);
                PQclear(rSel);
                rollbackTx();
                res.status = notFound ? 404 : 500;
                res.set_content(notFound ? "{\"error\":\"Product not found\"}" : "{\"error\":\"Database error\"}", "application/json");
                return;
            }

            name = PQgetvalue(rSel, 0, 0);
            bool validRow = parseNonNegInt(PQgetvalue(rSel, 0, 1), price) &&
                            parseNonNegInt(PQgetvalue(rSel, 0, 2), curStock);
            PQclear(rSel);

            if (!validRow) {
                rollbackTx();
                res.status = 500;
                res.set_content("{\"error\":\"Corrupted price or stock record\"}", "application/json");
                return;
            }

            if (curStock < qty) {
                rollbackTx();
                res.status = 400;
                res.set_content("{\"error\":\"Only " + to_string(curStock) + " in stock\"}", "application/json");
                return;
            }

            string newStock = to_string(curStock - qty);
            const char* pUpd[2] = { newStock.c_str(), normId.c_str() };
            string updSql = "UPDATE " + table + " SET stock = $1 WHERE id = $2;";
            PGresult* rUpd = PQexecParams(dbConn, updSql.c_str(), 2, nullptr, pUpd, nullptr, nullptr, 0);
            bool updOk = (PQresultStatus(rUpd) == PGRES_COMMAND_OK);
            PQclear(rUpd);

            if (!updOk) {
                rollbackTx();
                res.status = 500;
                res.set_content("{\"error\":\"Failed to update stock\"}", "application/json");
                return;
            }

            PGresult* commitRes = PQexec(dbConn, "COMMIT;");
            bool commitOk = (PQresultStatus(commitRes) == PGRES_COMMAND_OK);
            PQclear(commitRes);
            if (!commitOk) {
                rollbackTx();
                res.status = 500;
                res.set_content("{\"error\":\"Failed to commit order\"}", "application/json");
                return;
            }
        }

        long long subtotal = static_cast<long long>(price) * qty;
        long long disc = 0;
        string discMsg;
        computeDiscount(subtotal, qty, disc, discMsg);
        long long total = subtotal - disc;

        ostringstream out;
        out << "{\"product\":\"" << jsonEscape(name) << "\""
            << ",\"qty\":" << qty
            << ",\"unitPrice\":" << price
            << ",\"subtotal\":" << subtotal
            << ",\"discountMsg\":\"" << jsonEscape(discMsg) << "\""
            << ",\"discount\":" << disc
            << ",\"total\":" << total << "}";
        res.set_content(out.str(), "application/json");
    });

    cout << " [WEB] Open http://localhost:8080 in your browser (Ctrl+C to stop)" << endl;
    const char* portEnv = getenv("PORT");
    int port = 8080;
    if (portEnv && portEnv[0] != '\0') {
        int parsedPort = 0;
        if (parseNonNegInt(portEnv, parsedPort) && parsedPort > 0 && parsedPort <= 65535) {
            port = parsedPort;
        }
    }

    cout << " [WEB] Listening on 0.0.0.0:" << port << endl;
    svr.listen("0.0.0.0", port);

    PQfinish(dbConn);
    return 0;
}
