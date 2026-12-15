/*
 =========================================
   APPLE RETAIL MANAGEMENT SYSTEM
   C++ HTTP Server + Neon PostgreSQL + HTML UI
 =========================================
*/
#include "httplib.h"
#include <libpq-fe.h>
#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <cstdlib>

using namespace std;

// ============================================================
//  CONFIG
// ============================================================

const int    MAX_PRICE      = 100000;
const int    MAX_STOCK      = 100000;

// Safe placeholder for GitHub — real URL is passed via DATABASE_URL at runtime
const char* envPass = getenv("ADMIN_PASSWORD");
const string ADMIN_PASSWORD = (envPass && envPass[0] != '\0') ? envPass : "apple123";

const string DEFAULT_NEON_URL =
    "postgresql://neondb_owner:YOUR_PASSWORD@ep-green-night-biiliprx-pooler.c-5.ap-southeast-1.aws.neon.tech/neondb?sslmode=require";

PGconn* dbConn = nullptr;

// ============================================================
//  JSON & DATABASE HELPERS
// ============================================================

string jsonEscape(const string& s) {
    string out;
    for (char c : s) {
        if (c == '"')       out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else                out += c;
    }
    return out;
}

bool execSQL(const string& query) {
    PGresult* res = PQexec(dbConn, query.c_str());
    bool ok = (PQresultStatus(res) == PGRES_COMMAND_OK);
    if (!ok) cerr << " [DB ERROR] " << PQerrorMessage(dbConn) << endl;
    PQclear(res);
    return ok;
}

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

string getTableName(const string& type) {
    if (type == "iphone")  return "iphones";
    if (type == "laptop")  return "laptops";
    if (type == "airpods") return "airpods";
    return "";
}

string buildCatalogJSON() {
    ostringstream out;
    out << "{";

    // iPhones
    out << "\"iphones\":[";
    PGresult* r1 = PQexec(dbConn, "SELECT id, model, chip, storage, color, price, stock FROM iphones ORDER BY id;");
    if (PQresultStatus(r1) == PGRES_TUPLES_OK) {
        for (int i = 0; i < PQntuples(r1); i++) {
            if (i > 0) out << ",";
            out << "{\"id\":" << PQgetvalue(r1, i, 0)
                << ",\"model\":\"" << jsonEscape(PQgetvalue(r1, i, 1)) << "\""
                << ",\"chip\":\"" << jsonEscape(PQgetvalue(r1, i, 2)) << "\""
                << ",\"storage\":\"" << jsonEscape(PQgetvalue(r1, i, 3)) << "\""
                << ",\"color\":\"" << jsonEscape(PQgetvalue(r1, i, 4)) << "\""
                << ",\"price\":" << PQgetvalue(r1, i, 5)
                << ",\"stock\":" << PQgetvalue(r1, i, 6) << "}";
        }
    }
    PQclear(r1);
    out << "],";

    // Laptops
    out << "\"laptops\":[";
    PGresult* r2 = PQexec(dbConn, "SELECT id, model, chip, ram, storage, price, stock FROM laptops ORDER BY id;");
    if (PQresultStatus(r2) == PGRES_TUPLES_OK) {
        for (int i = 0; i < PQntuples(r2); i++) {
            if (i > 0) out << ",";
            out << "{\"id\":" << PQgetvalue(r2, i, 0)
                << ",\"model\":\"" << jsonEscape(PQgetvalue(r2, i, 1)) << "\""
                << ",\"chip\":\"" << jsonEscape(PQgetvalue(r2, i, 2)) << "\""
                << ",\"ram\":\"" << jsonEscape(PQgetvalue(r2, i, 3)) << "\""
                << ",\"storage\":\"" << jsonEscape(PQgetvalue(r2, i, 4)) << "\""
                << ",\"price\":" << PQgetvalue(r2, i, 5)
                << ",\"stock\":" << PQgetvalue(r2, i, 6) << "}";
        }
    }
    PQclear(r2);
    out << "],";

    // AirPods
    out << "\"airpods\":[";
    PGresult* r3 = PQexec(dbConn, "SELECT id, model, generation, feature, battery, price, stock FROM airpods ORDER BY id;");
    if (PQresultStatus(r3) == PGRES_TUPLES_OK) {
        for (int i = 0; i < PQntuples(r3); i++) {
            if (i > 0) out << ",";
            out << "{\"id\":" << PQgetvalue(r3, i, 0)
                << ",\"model\":\"" << jsonEscape(PQgetvalue(r3, i, 1)) << "\""
                << ",\"generation\":\"" << jsonEscape(PQgetvalue(r3, i, 2)) << "\""
                << ",\"feature\":\"" << jsonEscape(PQgetvalue(r3, i, 3)) << "\""
                << ",\"battery\":" << PQgetvalue(r3, i, 4)
                << ",\"price\":" << PQgetvalue(r3, i, 5)
                << ",\"stock\":" << PQgetvalue(r3, i, 6) << "}";
        }
    }
    PQclear(r3);
    out << "]}";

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

    // Get full catalog
    svr.Get("/api/catalog", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(buildCatalogJSON(), "application/json");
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

    // Buy product
    svr.Post("/api/buy", [](const httplib::Request& req, httplib::Response& res) {
        string table = getTableName(req.get_param_value("type"));
        string id    = req.get_param_value("id");
        int qty      = stoi(req.get_param_value("qty"));

        if (table.empty() || id.empty() || qty <= 0) {
            res.status = 400;
            res.set_content("{\"error\":\"Invalid purchase request\"}", "application/json");
            return;
        }

        const char* pSel[1] = { id.c_str() };
        string selSql = "SELECT model, price, stock FROM " + table + " WHERE id = $1;";
        PGresult* rSel = PQexecParams(dbConn, selSql.c_str(), 1, nullptr, pSel, nullptr, nullptr, 0);

        if (PQresultStatus(rSel) != PGRES_TUPLES_OK || PQntuples(rSel) == 0) {
            PQclear(rSel);
            res.status = 404;
            res.set_content("{\"error\":\"Product not found\"}", "application/json");
            return;
        }

        string name   = PQgetvalue(rSel, 0, 0);
        int price     = stoi(PQgetvalue(rSel, 0, 1));
        int curStock  = stoi(PQgetvalue(rSel, 0, 2));
        PQclear(rSel);

        if (curStock < qty) {
            res.status = 400;
            res.set_content("{\"error\":\"Only " + to_string(curStock) + " in stock\"}", "application/json");
            return;
        }

        string newStock = to_string(curStock - qty);
        const char* pUpd[2] = { newStock.c_str(), id.c_str() };
        string updSql = "UPDATE " + table + " SET stock = $1 WHERE id = $2;";
        PGresult* rUpd = PQexecParams(dbConn, updSql.c_str(), 2, nullptr, pUpd, nullptr, nullptr, 0);
        bool ok = (PQresultStatus(rUpd) == PGRES_COMMAND_OK);
        PQclear(rUpd);

        if (!ok) {
            res.status = 500;
            res.set_content("{\"error\":\"Failed to update stock\"}", "application/json");
            return;
        }

        long long total = (long long)price * qty;
        long long disc  = 0;
        string discMsg  = "None";

        if (total >= 5000)      { disc = total * 15 / 100; discMsg = "15% (Order >= $5000)"; }
        else if (total >= 2000) { disc = total * 10 / 100; discMsg = "10% (Order >= $2000)"; }
        else if (qty >= 3)      { disc = total * 5 / 100;  discMsg = "5% (Qty >= 3)"; }
        total -= disc;

        ostringstream out;
        out << "{\"product\":\"" << jsonEscape(name) << "\""
            << ",\"qty\":" << qty
            << ",\"unitPrice\":" << price
            << ",\"discountMsg\":\"" << discMsg << "\""
            << ",\"discount\":" << disc
            << ",\"total\":" << total << "}";
        res.set_content(out.str(), "application/json");
    });

    cout << " [WEB] Open http://localhost:8080 in your browser (Ctrl+C to stop)" << endl;
    const char* portEnv = getenv("PORT");
    int port = (portEnv && portEnv[0] != '\0') ? stoi(portEnv) : 8080;

    cout << " [WEB] Listening on 0.0.0.0:" << port << endl;
    svr.listen("0.0.0.0", port);

    PQfinish(dbConn);
    return 0;
}
