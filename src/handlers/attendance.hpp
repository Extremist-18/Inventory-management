#pragma once
#include "auth/guard.hpp"
#define ll long long
inline void registerAttendanceRoutes(App &app,Pool &pool){
    app.get("/sites/:id/workers",requireAuth(pool,[&pool](Request &req,Response &res){
        int id;
        if(!idParam(req,res,"id",id))   return;
        auto conn=pool.acquire();   pqxx::work tx(*conn);
        if(!canAccessSite(tx,req,id)){
            res.error(403,"No Access to this site");    return;
        }

        auto x=tx.exec("Select id,name,phone,role,daily_wage FROM workers where site_id=$1 and is_active order by name",pqxx::params{id});
        tx.commit();
        nlohmann::json arr=nlohmann::json::array();
        for(auto i:x){
            arr.push_back({{"id",i["id"].as<int>()},{"name",i["name"].as<std::string>()},{"phone",nullableText(i["phone"])},
            {"role",nullableText(i["role"])},{"daily_wage",i["daily_wage"].is_null()?nlohmann::json(nullptr):nlohmann::json(i["daily_wage"].as<double>())}});
        }
        res.json(200,arr);
    }));

    app.post("/sites/:id/workers", requireAdmin(pool, [&pool](Request& req, Response& res){
        int id; 
        if(!idParam(req,res,"id",id)) return;
        nlohmann::json j; 
        if(!jsonBody(req,res,j)) return;
        std::string name = j.value("name","");
        if(name.empty() || name.size()>100) {res.error(400,"name required"); return; }

        std::string phone = j.value("phone",""), role=j.value("role","");
        double wage=j.value("daily_wage",0.0);
        auto conn=pool.acquire(); 
        pqxx::work tx(*conn);
        auto r = tx.exec("INSERT INTO workers (site_id, name, phone, role, daily_wage) VALUES ($1,$2,NULLIF($3,''),NULLIF($4,''),NULLIF($5::numeric,0)) RETURNING id",
          pqxx::params{id,name,phone,role,wage});
        audit(tx,"workers",r[0][0].as<long long>(),"WORKER_CREATED",req.user_id, j);
        tx.commit();
        res.json(201,{{"id",r[0][0].as<int>()}});
    }));

    app.post("/sites/:id/attendance", requireAuth(pool, [&pool](Request& req, Response& res){
        int id; 
        if(!idParam(req,res,"id",id)) return;
        nlohmann::json j; 
        if(!jsonBody(req,res,j)) return;
        if(!j.contains("entries") || !j["entries"].is_array() || j["entries"].empty()){
            res.error(400, "entries must be a non-empty array"); return;
        }
        if(j["entries"].size()>500) { res.error(400,"at most 500 entries per call"); return; }

        auto conn = pool.acquire(); 
        pqxx::work tx(*conn);
        if(!canAccessSite(tx,req,id)) { res.error(403,"no access to this site"); return; }
        setUser(tx,req.user_id);

        std::vector<int> ids;
        for(auto& e:j["entries"]){
            if(!e.contains("worker_id") || !e["worker_id"].is_number_integer()){
                res.error(400,"each entry needs an integer worker_id"); return;
            }
            int wid = e["worker_id"].get<int>();
            std::string status = e.value("status","PRESENT");
            if(status!="PRESENT" && status != "ABSENT" && status!="HALF_DAY" && status!="LEAVE"){
                res.error(400,"status must be PRESENT|ABSENT|HALF_DAY|LEAVE"); return;
            }
            ids.push_back(wid);
        }
        auto chk = tx.exec("SELECT count(*) FROM workers WHERE site_id = $1 AND id = ANY($2::int[]) AND is_active",pqxx::params{id, ids});
        if(chk[0][0].as<int>()!=(int)ids.size()){
            res.error(400,"one or more workers do not belong to this site"); return;
        }
        for(auto& e : j["entries"]){
            int wid = e["worker_id"].get<int>();
            std::string status = e.value("status", "PRESENT");
            std::string note   = e.value("note", "");
            tx.exec("INSERT INTO attendance (site_id, worker_id, att_date, status, note, marked_by) "
              "VALUES ($1,$2, (now() AT TIME ZONE 'Asia/Kolkata')::date, $3, NULLIF($4,''), $5) ON CONFLICT (worker_id, att_date) DO UPDATE "
              "SET status = EXCLUDED.status, note = EXCLUDED.note, marked_by = EXCLUDED.marked_by, updated_at = now()",pqxx::params{id, wid, status, note, req.user_id});
        }
        audit(tx,"attendance",id,"ATTENDANCE_MARKED",req.user_id,{{"site_id", id},{"entries", (int)j["entries"].size()}});
        tx.commit();
        res.json(200,{{"ok",true},{"marked",j["entries"].size()}});
    }));

    app.get("/sites/:id/attendance", requireAuth(pool,[&pool](Request& req, Response& res){
        int id; 
        if(!idParam(req,res,"id",id)) return;
        std::string date =req.query.count("date")?req.query["date"]:"";
        if(!date.empty() && !isIsoDate(date)) { res.error(400,"Date must be YYYY-MM-DD"); return;}
        auto conn = pool.acquire(); 
        pqxx::work tx(*conn);
        if(!canAccessSite(tx,req,id)) {res.error(403,"No access to this site"); return; }
        auto x = tx.exec("SELECT w.id AS worker_id, w.name, w.role, w.phone,COALESCE(a.status, 'NOT_MARKED') AS status, a.note, a.att_date::text AS att_date "
          "FROM workers w LEFT JOIN attendance a ON a.worker_id = w.id AND a.att_date = COALESCE(NULLIF($2::text,'')::date, (now() AT TIME ZONE 'Asia/Kolkata')::date) WHERE w.site_id = $1 AND w.is_active ORDER BY w.name",
          pqxx::params{id, date});
        tx.commit();
        nlohmann::json arr = nlohmann::json::array();
        for (auto i : x) arr.push_back({
            {"worker_id", i["worker_id"].as<int>()},{"name", i["name"].as<std::string>()},{"role", nullableText(i["role"])}, {"phone", nullableText(i["phone"])},
            {"status", i["status"].as<std::string>()},{"note", nullableText(i["note"])},{"date", nullableText(i["att_date"])}
        });
        res.json(200, arr);
    }));


    app.get("/admin/attendance/today",requireAdmin(pool,[&pool](Request&, Response& res){
        auto conn = pool.acquire(); 
        pqxx::work tx(*conn);
        auto x=tx.exec("SELECT s.id AS site_id, s.name AS site, "
          "COALESCE(SUM(d.present_headcount),0)::int AS present, COALESCE(SUM(d.present_pay_units),0) AS present_pay_units, COALESCE(SUM(d.absent),0)::int AS absent, COALESCE(SUM(d.half_day),0)::int AS half_day, "
          "COALESCE(SUM(d.leave_count),0)::int AS leave_count, COALESCE(SUM(d.total_marked),0)::int AS total_marked, "
          "(SELECT count(*) FROM workers w WHERE w.site_id = s.id AND w.is_active) AS active_workers FROM sites s LEFT JOIN attendance_daily d ON d.site_id = s.id "
          "AND d.att_date = (now() AT TIME ZONE 'Asia/Kolkata')::date WHERE s.is_active GROUP BY s.id, s.name ORDER BY s.id");
        tx.commit();
        nlohmann::json arr = nlohmann::json::array();
        int grand=0; 
        double grandPay=0;
        for(auto i:x){
            int p =i["present"].as<int>(); 
            grand += p;
            grandPay += i["present_pay_units"].as<double>();
            arr.push_back({
                {"site_id", i["site_id"].as<int>()}, {"site", i["site"].as<std::string>()},{"present", p}, {"present_pay_units", i["present_pay_units"].as<double>()},
                {"absent", i["absent"].as<int>()}, {"half_day", i["half_day"].as<int>()},{"leave", i["leave_count"].as<int>()},{"total_marked", i["total_marked"].as<int>()},{"active_workers", i["active_workers"].as<int>()}
            });
        }
        res.json(200,{{"date","today"},{"grand_total_present",grand},{"grand_total_pay_units", grandPay},{"sites",arr}});
    }));

    app.get("/admin/attendance", requireAdmin(pool,[&pool](Request& req, Response& res){
        std::string from = req.query.count("from")?req.query["from"]:"";
        std::string to   = req.query.count("to")?req.query["to"]:"";
        int siteFilter = 0;
        if(!from.empty() && !isIsoDate(from)){ res.error(400,"From must be YYYY-MM-DD"); return; }
        if(!to.empty() && !isIsoDate(to)){ res.error(400,"To must be YYYY-MM-DD"); return; }
        if(req.query.count("site_id") && !req.query["site_id"].empty()){
            try {siteFilter = std::stoi(req.query["site_id"]); }
            catch (...) { res.error(400, "invalid site_id"); return; }
        }
        auto conn = pool.acquire(); pqxx::work tx(*conn);
        auto x = tx.exec(
          "SELECT d.site_id, d.site, d.att_date::text AS date, d.present_headcount, d.present_pay_units, d.absent, d.half_day, "
          "d.leave_count, d.total_marked FROM attendance_daily d WHERE ($1::text = '' OR d.att_date >= $1::date) AND ($2::text = '' OR d.att_date<=$2::date) "
          "and ($3::int = 0 OR d.site_id = $3::int) ORDER BY d.att_date DESC, d.site_id LIMIT 500",pqxx::params{from, to, siteFilter});
        tx.commit();
        nlohmann::json arr = nlohmann::json::array();
        for(auto i:x) arr.push_back({
            {"site_id",i["site_id"].as<int>()}, {"site", i["site"].as<std::string>()},{"date",i["date"].as<std::string>()},
            {"present",i["present_headcount"].as<ll>()},{"present_pay_units", i["present_pay_units"].as<double>()},{"absent",i["absent"].as<ll>()}, {"half_day", i["half_day"].as<ll>()},
            {"leave",i["leave_count"].as<ll>()},{"total_marked",i["total_marked"].as<ll>()}
        });
        res.json(200, arr);
    }));


    // ADMIN: per-worker totals for any period. 
    app.get("/admin/attendance/workers", requireAdmin(pool, [&pool](Request& req, Response& res){
        std::string from= req.query.count("from")?req.query["from"]:"";
        std::string to=req.query.count("to")?req.query["to"]:"";
        if(!from.empty() && !isIsoDate(from)){ res.error(400, "From must be YYYY-MM-DD"); return; }
        if(!to.empty() && !isIsoDate(to)){ res.error(400, "To must be YYYY-MM-DD"); return; }
        int siteFilter = 0;
        if(req.query.count("site_id") && !req.query["site_id"].empty()){
            try{ siteFilter = std::stoi(req.query["site_id"]); }catch(...){ res.error(400, "invalid site_id"); return; }
        }
        auto conn = pool.acquire(); pqxx::work tx(*conn);
        auto x = tx.exec(
          "WITH r AS (SELECT COALESCE(NULLIF($1::text,'')::date, (now() AT TIME ZONE 'Asia/Kolkata')::date) AS f,COALESCE(NULLIF($2::text,'')::date, (now() AT TIME ZONE 'Asia/Kolkata')::date) AS t) "
          "SELECT w.id, w.name, w.role, s.id AS site_id, s.name AS site, w.daily_wage::float8 AS wage, COUNT(a.id) FILTER (WHERE a.status = 'PRESENT') AS present, COUNT(a.id) FILTER (WHERE a.status = 'HALF_DAY') AS half_day, "
          "COUNT(a.id) FILTER (WHERE a.status = 'ABSENT') AS absent,COUNT(a.id) FILTER (WHERE a.status = 'LEAVE') AS leave_days,COUNT(a.id) AS marked "
          "FROM workers w JOIN sites s ON s.id = w.site_id CROSS JOIN r LEFT JOIN attendance a ON a.worker_id = w.id AND a.att_date BETWEEN r.f AND r.t "
          "WHERE w.is_active AND ($3::int = 0 OR w.site_id = $3::int) GROUP BY w.id, w.name, w.role, s.id, s.name, w.daily_wage ORDER BY s.name, w.name",
          pqxx::params{from, to, siteFilter});
        tx.commit();
        nlohmann::json arr = nlohmann::json::array();
        for(auto i : x){
            ll p = i["present"].as<ll>(), h = i["half_day"].as<ll>();
            double units = (double)p + 0.5 * (double)h;
            bool hasWage = !i["wage"].is_null();
            arr.push_back({{"worker_id", i["id"].as<int>()}, {"name", i["name"].as<std::string>()}, {"role", nullableText(i["role"])},
                {"site_id", i["site_id"].as<int>()}, {"site", i["site"].as<std::string>()},
                {"present", p}, {"half_day", h}, {"absent", i["absent"].as<ll>()}, {"leave", i["leave_days"].as<ll>()},
                {"marked", i["marked"].as<ll>()}, {"pay_units", units},
                {"daily_wage", hasWage ? nlohmann::json(i["wage"].as<double>()) : nlohmann::json(nullptr)},
                {"amount", hasWage ? nlohmann::json(units * i["wage"].as<double>()) : nlohmann::json(nullptr)}});
        }
        res.json(200, arr);
    }));
}