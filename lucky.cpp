#include <crow.h>
#include <crow/middlewares/cors.h>
#include <sqlite3.h>
#include <iostream>
#include <string>
#include <vector>
#include <algorithm>
#include <ctime>
#include <utility>
#include <unordered_map>
#include <queue>

using namespace std;

// ==========================================
// DATABASE CONFIGURATION
// ==========================================
const string DATABASE_PATH = "hospital.db";

struct QueueAppointment {
    string id, patient_id, patient_name, doctor_id, clinic_id;
    string date, time, symptom_category, queue_category;
    int queue_number, queue_position, estimated_wait_minutes;
    string status;
};

// ==========================================
// HELPER FUNCTIONS
// ==========================================
string getColumnText(sqlite3_stmt* stmt, int columnIndex) {
    const unsigned char* value = sqlite3_column_text(stmt, columnIndex);
    return value ? reinterpret_cast<const char*>(value) : "";
}

crow::response jsonError(int statusCode, const string& message) {
    crow::json::wvalue body;
    body["error"] = message;
    return crow::response(statusCode, body);
}

string classifyQueue(const string& symptom) {
    if (symptom == "Bleeding" || symptom == "Extreme Pain") return "RED";
    if (symptom == "Mild Pain") return "YELLOW";
    return "GREEN";
}

void sortQueueByPriority(vector<QueueAppointment>& queue) {
    std::stable_sort(queue.begin(), queue.end(), [](const QueueAppointment& a, const QueueAppointment& b) {
        if (a.status == "in_progress" && b.status != "in_progress") return true;
        if (b.status == "in_progress" && a.status != "in_progress") return false;
        bool aIsRed = (a.queue_category == "RED");
        bool bIsRed = (b.queue_category == "RED");
        if (aIsRed && !bIsRed) return true;
        if (!aIsRed && bIsRed) return false;
        return a.queue_number < b.queue_number;
        });
    int pos = 1;
    for (auto& appt : queue) {
        appt.queue_position = pos;
        appt.estimated_wait_minutes = (pos - 1) * 20;
        pos++;
    }
}

// ==========================================
// INITIALIZE DATABASE
// ==========================================
bool initializeDatabase() {
    sqlite3* db = nullptr;
    if (sqlite3_open(DATABASE_PATH.c_str(), &db) != SQLITE_OK) return false;

    const char* sql = R"(
        CREATE TABLE IF NOT EXISTS patients (
            id INTEGER PRIMARY KEY AUTOINCREMENT, 
            full_name TEXT NOT NULL, 
            phone TEXT NOT NULL, 
            email TEXT
        );
        CREATE TABLE IF NOT EXISTS clinics (
            id TEXT PRIMARY KEY, 
            name TEXT NOT NULL, 
            description TEXT, 
            floor TEXT, 
            location_id TEXT
        );
        CREATE TABLE IF NOT EXISTS doctors (
            id TEXT PRIMARY KEY, 
            name TEXT NOT NULL, 
            specialty TEXT NOT NULL, 
            clinic_id TEXT NOT NULL, 
            FOREIGN KEY (clinic_id) REFERENCES clinics(id)
        );
        CREATE TABLE IF NOT EXISTS doctor_schedules (
            id INTEGER PRIMARY KEY AUTOINCREMENT, 
            doctor_id TEXT NOT NULL, 
            day TEXT NOT NULL, 
            start_time TEXT NOT NULL, 
            end_time TEXT NOT NULL
        );
        CREATE TABLE IF NOT EXISTS appointments (
            id TEXT PRIMARY KEY, 
            patient_id TEXT NOT NULL, 
            doctor_id TEXT NOT NULL, 
            clinic_id TEXT NOT NULL, 
            appointment_date TEXT NOT NULL, 
            appointment_time TEXT NOT NULL, 
            symptom_category TEXT NOT NULL, 
            queue_category TEXT NOT NULL, 
            queue_number INTEGER NOT NULL, 
            queue_position INTEGER NOT NULL, 
            status TEXT NOT NULL, 
            estimated_wait_minutes INTEGER NOT NULL
        );
        
        CREATE TABLE IF NOT EXISTS hospital_locations (
            id TEXT PRIMARY KEY, 
            name TEXT NOT NULL, 
            type TEXT NOT NULL
        );
        CREATE TABLE IF NOT EXISTS hospital_paths (
            source_id TEXT NOT NULL, 
            target_id TEXT NOT NULL, 
            distance INTEGER NOT NULL, 
            instructions TEXT, 
            PRIMARY KEY (source_id, target_id)
        );
    )";

    char* errMsg = nullptr;
    sqlite3_exec(db, sql, nullptr, nullptr, &errMsg);

    // SEED MAP GRAPH IF EMPTY
    sqlite3_stmt* stmt;
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM hospital_locations;", -1, &stmt, nullptr);
    sqlite3_step(stmt);
    if (sqlite3_column_int(stmt, 0) == 0) {
        const char* seedSql = R"(
            INSERT INTO hospital_locations (id, name, type) VALUES 
            ('entrance', 'Main Entrance', 'entrance'), 
            ('reception', 'Main Reception', 'reception'),
            ('c1', 'Cardiology Clinic', 'clinic'), 
            ('c2', 'Dental Clinic', 'clinic');
            
            INSERT INTO hospital_paths (source_id, target_id, distance, instructions) VALUES
            ('entrance', 'reception', 10, 'Walk straight to the reception desk'),
            ('reception', 'entrance', 10, 'Walk back to the main entrance'),
            ('reception', 'c1', 20, 'Take the left corridor to Cardiology'),
            ('c1', 'reception', 20, 'Go back through the left corridor to reception'),
            ('reception', 'c2', 25, 'Take the right corridor to Dental Clinic'),
            ('c2', 'reception', 25, 'Go back through the right corridor to reception'),
            ('c1', 'c2', 15, 'Cross the hallway to the opposite side');
        )";
        sqlite3_exec(db, seedSql, nullptr, nullptr, nullptr);
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return true;
}

// ==========================================
// MAIN FUNCTION
// ==========================================
int main() {
    cout << "====================================\n       SMART CLINIC BACKEND\n====================================\n";
    if (!initializeDatabase()) { cerr << "DB Initialization Error!" << endl; return 1; }

    crow::App<crow::CORSHandler> app;
    auto& cors = app.get_middleware<crow::CORSHandler>();
    cors.global().headers("*").methods("POST"_method, "GET"_method, "PUT"_method, "OPTIONS"_method).origin("*");

    // 1. HEALTH CHECK
    CROW_ROUTE(app, "/api/health")([]() { crow::json::wvalue r; r["status"] = "ok"; return r; });

    // 2. PATIENT REGISTRATION
    CROW_ROUTE(app, "/api/patients").methods(crow::HTTPMethod::POST)([](const crow::request& req) {
        auto body = crow::json::load(req.body);
        if (!body) return jsonError(400, "Invalid JSON data");
        string fullName = body.has("full_name") ? string(body["full_name"].s()) : "Patient";
        string phone = body.has("phone") ? string(body["phone"].s()) : "0000000000";
        string email = body.has("email") ? string(body["email"].s()) : "";

        sqlite3* db; sqlite3_open(DATABASE_PATH.c_str(), &db);
        sqlite3_stmt* stmt; sqlite3_prepare_v2(db, "INSERT INTO patients (full_name, phone, email) VALUES (?, ?, ?);", -1, &stmt, nullptr);
        sqlite3_bind_text(stmt, 1, fullName.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, phone.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, email.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
        int pid = static_cast<int>(sqlite3_last_insert_rowid(db));
        sqlite3_finalize(stmt); sqlite3_close(db);

        crow::json::wvalue r; r["id"] = "p" + to_string(pid); r["full_name"] = fullName;
        return crow::response(201, r);
        });

    // 3. GET CLINICS
    CROW_ROUTE(app, "/api/clinics").methods(crow::HTTPMethod::GET)([]() {
        sqlite3* db; sqlite3_open(DATABASE_PATH.c_str(), &db);
        sqlite3_stmt* stmt; sqlite3_prepare_v2(db, "SELECT id, name, description, floor, location_id FROM clinics;", -1, &stmt, nullptr);
        crow::json::wvalue::list clinics;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            crow::json::wvalue c;
            c["id"] = getColumnText(stmt, 0);
            c["name"] = getColumnText(stmt, 1);
            c["description"] = getColumnText(stmt, 2);
            c["floor"] = getColumnText(stmt, 3);
            c["location_id"] = getColumnText(stmt, 4);
            clinics.push_back(std::move(c));
        }
        sqlite3_finalize(stmt); sqlite3_close(db);
        return crow::response(200, crow::json::wvalue(clinics));
        });

    // 4. GET DOCTORS
    CROW_ROUTE(app, "/api/doctors").methods(crow::HTTPMethod::GET)([](const crow::request& req) {
        sqlite3* db; sqlite3_open(DATABASE_PATH.c_str(), &db);
        const char* clinicId = req.url_params.get("clinicId");

        string sql = "SELECT id, name, specialty, clinic_id FROM doctors";
        if (clinicId) sql += " WHERE clinic_id = ?";
        sql += ";";

        sqlite3_stmt* stmt; sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr);
        if (clinicId) sqlite3_bind_text(stmt, 1, clinicId, -1, SQLITE_TRANSIENT);

        crow::json::wvalue::list doctors;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            crow::json::wvalue d;
            d["id"] = getColumnText(stmt, 0);
            d["name"] = getColumnText(stmt, 1);
            d["specialty"] = getColumnText(stmt, 2);
            d["clinic_id"] = getColumnText(stmt, 3);
            doctors.push_back(std::move(d));
        }
        sqlite3_finalize(stmt); sqlite3_close(db);
        return crow::response(200, crow::json::wvalue(doctors));
        });

    // 5. GET AVAILABLE SLOTS
    CROW_ROUTE(app, "/api/appointments/available-slots").methods(crow::HTTPMethod::GET)([](const crow::request& req) {
        const char* doctorId = req.url_params.get("doctorId");
        const char* date = req.url_params.get("date");

        vector<string> allSlots = { "09:00", "09:30", "10:00", "10:30", "11:00", "11:30", "12:00", "12:30", "13:00" };
        vector<string> booked;

        if (doctorId && date) {
            sqlite3* db; sqlite3_open(DATABASE_PATH.c_str(), &db);
            sqlite3_stmt* stmt; sqlite3_prepare_v2(db, "SELECT appointment_time FROM appointments WHERE doctor_id = ? AND appointment_date = ? AND status != 'completed';", -1, &stmt, nullptr);
            sqlite3_bind_text(stmt, 1, doctorId, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, date, -1, SQLITE_TRANSIENT);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                booked.push_back(getColumnText(stmt, 0));
            }
            sqlite3_finalize(stmt); sqlite3_close(db);
        }

        crow::json::wvalue::list avail;
        for (const string& slot : allSlots) {
            if (find(booked.begin(), booked.end(), slot) == booked.end()) {
                avail.push_back(slot);
            }
        }
        return crow::response(200, crow::json::wvalue(avail));
        });

    // 6. CREATE APPOINTMENT (REAL SQLITE INSERT)
    CROW_ROUTE(app, "/api/appointments").methods(crow::HTTPMethod::POST)([](const crow::request& req) {
        auto body = crow::json::load(req.body);
        if (!body) return jsonError(400, "Invalid JSON data");

        string patientId = body.has("patient_id") ? string(body["patient_id"].s()) : "p1";
        string doctorId = body.has("doctor_id") ? string(body["doctor_id"].s()) : "d1";
        string clinicId = body.has("clinic_id") ? string(body["clinic_id"].s()) : "c1";
        string date = body.has("date") ? string(body["date"].s()) : "2026-11-02";
        string timeStr = body.has("time") ? string(body["time"].s()) : "09:00";
        string symptom = body.has("symptom_category") ? string(body["symptom_category"].s()) : "Normal Checkup";

        // If patient_name and phone are provided directly in appointment booking, ensure patient exists
        if (body.has("patient_name") && body.has("patient_phone")) {
            sqlite3* dbP; sqlite3_open(DATABASE_PATH.c_str(), &dbP);
            sqlite3_stmt* stmtP; sqlite3_prepare_v2(dbP, "INSERT INTO patients (full_name, phone) VALUES (?, ?);", -1, &stmtP, nullptr);
            sqlite3_bind_text(stmtP, 1, string(body["patient_name"].s()).c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmtP, 2, string(body["patient_phone"].s()).c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(stmtP);
            patientId = "p" + to_string(sqlite3_last_insert_rowid(dbP));
            sqlite3_finalize(stmtP); sqlite3_close(dbP);
        }

        string queueCategory = classifyQueue(symptom);

        sqlite3* db; sqlite3_open(DATABASE_PATH.c_str(), &db);

        // Count appointments today
        sqlite3_stmt* countStmt;
        sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM appointments WHERE doctor_id = ? AND appointment_date = ?;", -1, &countStmt, nullptr);
        sqlite3_bind_text(countStmt, 1, doctorId.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(countStmt, 2, date.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(countStmt);
        int todayCount = sqlite3_column_int(countStmt, 0);
        sqlite3_finalize(countStmt);

        int queueNumber = todayCount + 1;
        string appId = "a" + to_string(std::time(nullptr));

        // Insert into Appointments Table
        const char* insertSql = "INSERT INTO appointments (id, patient_id, doctor_id, clinic_id, appointment_date, appointment_time, symptom_category, queue_category, queue_number, queue_position, status, estimated_wait_minutes) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'waiting', ?);";
        sqlite3_stmt* insertStmt;
        sqlite3_prepare_v2(db, insertSql, -1, &insertStmt, nullptr);
        sqlite3_bind_text(insertStmt, 1, appId.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertStmt, 2, patientId.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertStmt, 3, doctorId.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertStmt, 4, clinicId.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertStmt, 5, date.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertStmt, 6, timeStr.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertStmt, 7, symptom.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertStmt, 8, queueCategory.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(insertStmt, 9, queueNumber);
        sqlite3_bind_int(insertStmt, 10, queueNumber);
        sqlite3_bind_int(insertStmt, 11, queueNumber * 20);

        sqlite3_step(insertStmt);
        sqlite3_finalize(insertStmt);
        sqlite3_close(db);

        crow::json::wvalue response;
        response["id"] = appId;
        response["patient_id"] = patientId;
        response["doctor_id"] = doctorId;
        response["clinic_id"] = clinicId;
        response["date"] = date;
        response["time"] = timeStr;
        response["symptom_category"] = symptom;
        response["queue_category"] = queueCategory;
        response["queue_number"] = queueNumber;
        response["status"] = "waiting";

        cout << "New Appointment created & saved to DB: " << appId << " Priority: " << queueCategory << "\n";
        return crow::response(201, response);
        });

    // 7. GET APPOINTMENT BY ID
    CROW_ROUTE(app, "/api/appointments/<string>").methods(crow::HTTPMethod::GET)([](string id) {
        sqlite3* db; sqlite3_open(DATABASE_PATH.c_str(), &db);
        sqlite3_stmt* stmt; sqlite3_prepare_v2(db, "SELECT patient_id, doctor_id, clinic_id, appointment_date, appointment_time, symptom_category, queue_category, queue_number, queue_position, status, estimated_wait_minutes FROM appointments WHERE id = ?;", -1, &stmt, nullptr);
        sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);

        if (sqlite3_step(stmt) != SQLITE_ROW) {
            sqlite3_finalize(stmt); sqlite3_close(db);
            return jsonError(404, "Appointment not found");
        }

        crow::json::wvalue r;
        r["id"] = id;
        r["patient_id"] = getColumnText(stmt, 0);
        r["doctor_id"] = getColumnText(stmt, 1);
        r["clinic_id"] = getColumnText(stmt, 2);
        r["date"] = getColumnText(stmt, 3);
        r["time"] = getColumnText(stmt, 4);
        r["symptom_category"] = getColumnText(stmt, 5);
        r["queue_category"] = getColumnText(stmt, 6);
        r["queue_number"] = sqlite3_column_int(stmt, 7);
        r["queue_position"] = sqlite3_column_int(stmt, 8);
        r["status"] = getColumnText(stmt, 9);
        r["estimated_wait_minutes"] = sqlite3_column_int(stmt, 10);

        sqlite3_finalize(stmt); sqlite3_close(db);
        return crow::response(200, r);
        });

    // 8. DOCTOR LOGIN
    CROW_ROUTE(app, "/api/auth/doctor/login").methods(crow::HTTPMethod::POST)([](const crow::request& req) {
        auto body = crow::json::load(req.body);
        if (!body || !body.has("doctor_id")) return jsonError(400, "doctor_id is required");
        string doctorId = string(body["doctor_id"].s());

        sqlite3* db; sqlite3_open(DATABASE_PATH.c_str(), &db);
        sqlite3_stmt* stmt; sqlite3_prepare_v2(db, "SELECT id, name, specialty, clinic_id FROM doctors WHERE id = ?;", -1, &stmt, nullptr);
        sqlite3_bind_text(stmt, 1, doctorId.c_str(), -1, SQLITE_TRANSIENT);

        if (sqlite3_step(stmt) != SQLITE_ROW) {
            sqlite3_finalize(stmt); sqlite3_close(db);
            return jsonError(404, "Doctor not found");
        }

        crow::json::wvalue r;
        r["id"] = getColumnText(stmt, 0);
        r["name"] = getColumnText(stmt, 1);
        r["specialty"] = getColumnText(stmt, 2);
        r["clinic_id"] = getColumnText(stmt, 3);
        r["token"] = "token_" + doctorId;

        sqlite3_finalize(stmt); sqlite3_close(db);
        return crow::response(200, r);
        });

    // 9. DOCTOR QUEUE (REAL SQLITE QUERY + C++ PRIORITY SORTING)
    CROW_ROUTE(app, "/api/doctor/queue").methods(crow::HTTPMethod::GET)([](const crow::request& req) {
        const char* doctorId = req.url_params.get("doctorId");
        if (!doctorId) return jsonError(400, "doctorId query param is required");

        sqlite3* db; sqlite3_open(DATABASE_PATH.c_str(), &db);
        const char* sql = R"(
            SELECT a.id, a.patient_id, a.doctor_id, a.clinic_id, a.appointment_date, 
                   a.appointment_time, a.symptom_category, a.queue_category, 
                   a.queue_number, a.queue_position, a.status, a.estimated_wait_minutes,
                   COALESCE(p.full_name, 'Patient ' || a.patient_id) AS full_name
            FROM appointments a
            LEFT JOIN patients p ON (a.patient_id = ('p' || CAST(p.id AS TEXT)) OR a.patient_id = CAST(p.id AS TEXT))
            WHERE a.doctor_id = ? AND a.status IN ('waiting', 'in_progress')
            ORDER BY a.queue_number ASC;
        )";

        sqlite3_stmt* stmt; sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
        sqlite3_bind_text(stmt, 1, doctorId, -1, SQLITE_TRANSIENT);

        vector<QueueAppointment> rawQueue;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            QueueAppointment appt;
            appt.id = getColumnText(stmt, 0);
            appt.patient_id = getColumnText(stmt, 1);
            appt.doctor_id = getColumnText(stmt, 2);
            appt.clinic_id = getColumnText(stmt, 3);
            appt.date = getColumnText(stmt, 4);
            appt.time = getColumnText(stmt, 5);
            appt.symptom_category = getColumnText(stmt, 6);
            appt.queue_category = getColumnText(stmt, 7);
            appt.queue_number = sqlite3_column_int(stmt, 8);
            appt.queue_position = sqlite3_column_int(stmt, 9);
            appt.status = getColumnText(stmt, 10);
            appt.estimated_wait_minutes = sqlite3_column_int(stmt, 11);
            appt.patient_name = getColumnText(stmt, 12);

            rawQueue.push_back(appt);
        }
        sqlite3_finalize(stmt); sqlite3_close(db);

        // Apply Priority Algorithm
        sortQueueByPriority(rawQueue);

        crow::json::wvalue::list queueList;
        for (const auto& appt : rawQueue) {
            crow::json::wvalue item;
            item["id"] = appt.id;
            item["patient_id"] = appt.patient_id;
            item["patient_name"] = appt.patient_name;
            item["doctor_id"] = appt.doctor_id;
            item["clinic_id"] = appt.clinic_id;
            item["date"] = appt.date;
            item["time"] = appt.time;
            item["symptom_category"] = appt.symptom_category;
            item["queue_category"] = appt.queue_category;
            item["queue_number"] = appt.queue_number;
            item["queue_position"] = appt.queue_position;
            item["status"] = appt.status;
            item["estimated_wait_minutes"] = appt.estimated_wait_minutes;
            queueList.push_back(std::move(item));
        }

        return crow::response(200, crow::json::wvalue(queueList));
        });

    // 10. START APPOINTMENT
    CROW_ROUTE(app, "/api/doctor/appointments/<string>/start").methods(crow::HTTPMethod::POST)([](string id) {
        sqlite3* db; sqlite3_open(DATABASE_PATH.c_str(), &db);
        sqlite3_stmt* stmt; sqlite3_prepare_v2(db, "UPDATE appointments SET status = 'in_progress' WHERE id = ?;", -1, &stmt, nullptr);
        sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt); sqlite3_close(db);

        crow::json::wvalue r; r["id"] = id; r["status"] = "in_progress";
        return crow::response(200, r);
        });

    // 11. COMPLETE APPOINTMENT
    CROW_ROUTE(app, "/api/doctor/appointments/<string>/complete").methods(crow::HTTPMethod::POST)([](string id) {
        sqlite3* db; sqlite3_open(DATABASE_PATH.c_str(), &db);
        sqlite3_stmt* stmt; sqlite3_prepare_v2(db, "UPDATE appointments SET status = 'completed' WHERE id = ?;", -1, &stmt, nullptr);
        sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt); sqlite3_close(db);

        crow::json::wvalue r; r["id"] = id; r["status"] = "completed";
        return crow::response(200, r);
        });

    // 12. MAP LOCATIONS
    CROW_ROUTE(app, "/api/map/locations").methods(crow::HTTPMethod::GET)([]() {
        sqlite3* db; sqlite3_open(DATABASE_PATH.c_str(), &db);
        sqlite3_stmt* stmt; sqlite3_prepare_v2(db, "SELECT id, name, type FROM hospital_locations;", -1, &stmt, nullptr);
        crow::json::wvalue::list locs;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            crow::json::wvalue l;
            l["id"] = getColumnText(stmt, 0);
            l["name"] = getColumnText(stmt, 1);
            l["type"] = getColumnText(stmt, 2);
            locs.push_back(std::move(l));
        }
        sqlite3_finalize(stmt); sqlite3_close(db);
        return crow::response(200, crow::json::wvalue(locs));
        });

    // 13. DIJKSTRA ROUTE
    CROW_ROUTE(app, "/api/map/route").methods(crow::HTTPMethod::POST)([](const crow::request& req) {
        auto body = crow::json::load(req.body);
        if (!body) return jsonError(400, "Invalid JSON data");
        string startNode = body["start_location"].s();
        string endNode = body["end_location"].s();

        sqlite3* db; sqlite3_open(DATABASE_PATH.c_str(), &db);
        sqlite3_stmt* stmt; sqlite3_prepare_v2(db, "SELECT source_id, target_id, distance, instructions FROM hospital_paths;", -1, &stmt, nullptr);

        struct Edge { string target; int weight; string instr; };
        unordered_map<string, vector<Edge>> graph;

        while (sqlite3_step(stmt) == SQLITE_ROW) {
            string u = getColumnText(stmt, 0), v = getColumnText(stmt, 1);
            int w = sqlite3_column_int(stmt, 2);
            string instr = getColumnText(stmt, 3);
            graph[u].push_back({ v, w, instr });
        }
        sqlite3_finalize(stmt); sqlite3_close(db);

        unordered_map<string, int> dist;
        unordered_map<string, pair<string, string>> parent;
        for (const auto& pair : graph) { dist[pair.first] = 1e9; }

        priority_queue<pair<int, string>, vector<pair<int, string>>, greater<>> pq;
        dist[startNode] = 0;
        pq.push({ 0, startNode });

        while (!pq.empty()) {
            int currentDist = pq.top().first;
            string u = pq.top().second;
            pq.pop();

            if (u == endNode) break;
            if (currentDist > dist[u]) continue;

            for (const auto& edge : graph[u]) {
                string v = edge.target;
                int weight = edge.weight;
                if (dist[u] + weight < dist[v]) {
                    dist[v] = dist[u] + weight;
                    parent[v] = { u, edge.instr };
                    pq.push({ dist[v], v });
                }
            }
        }

        if (dist.find(endNode) == dist.end() || dist[endNode] == 1e9)
            return jsonError(404, "No path found");

        vector<crow::json::wvalue> instructions;
        string curr = endNode;
        while (curr != startNode) {
            auto p = parent[curr];
            crow::json::wvalue step;
            step["from"] = p.first;
            step["to"] = curr;
            step["instruction"] = p.second;
            instructions.push_back(std::move(step));
            curr = p.first;
        }
        std::reverse(instructions.begin(), instructions.end());

        crow::json::wvalue response;
        response["total_distance"] = dist[endNode];
        response["path"] = crow::json::wvalue::list(instructions.begin(), instructions.end());
        return crow::response(200, response);
        });

    cout << "\n====================================\n";
    cout << "  BACKEND FULLY INTEGRATED & READY!\n";
    cout << "  Server running at: http://localhost:18080\n";
    cout << "====================================\n";

    app.port(18080).multithreaded().run();
    return 0;
}