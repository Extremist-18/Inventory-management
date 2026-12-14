#pragma once
#include <cmath> 
#include "auth/guard.hpp"
#include <regex>
#include <sstream>
#include <vector>
#include <string>

inline void registerRccRoutes(App& app, Pool& pool){
    app.get("/rcc-types", requireAuth(pool, [&pool](Request& req, Response& res){
        const bool all = req.role == "admin" && req.query.count("all") && req.query["all"] == "1";
        auto conn = pool.acquire(); pqxx::work tx(*conn);
        auto x = tx.exec(
          "SELECT pt.id, pt.name, pt.size, pt.is_active, "
          "       bags_for(pt.id, (now() AT TIME ZONE 'Asia/Kolkata')::date) AS bags_per_unit "
          "FROM rcc_types pt WHERE ($1 OR pt.is_active) ORDER BY pt.name", pqxx::params{all});
        tx.commit();
        nlohmann::json arr = nlohmann::json::array();
        for(auto i:x){
            nlohmann::json bags = i["bags_per_unit"].is_null() ? nlohmann::json(nullptr) : nlohmann::json(i["bags_per_unit"].as<double>());
            arr.push_back({{"id", i["id"].as<int>()}, {"name", i["name"].as<std::string>()},{"size", nullableText(i["size"])}, {"is_active", i["is_active"].as<bool>()}, {"bags_per_unit", bags}});
        }
        res.json(200, arr);
    }));

    app.post("/rcc-types", requireAdmin(pool, [&pool](Request& req, Response& res){
        nlohmann::json j;
        if(!jsonBody(req, res, j)) return;
        std::string name = j.value("name", ""), size = j.value("size", "");
        if(name.empty() || name.size() > 100) { res.error(400, "name required (max 100 chars)"); return; }
        if(size.size() > 100) { res.error(400, "size max 100 chars"); return; }
        bool hasBags = j.contains("bags_per_unit");
        double bags = 0;
        if(hasBags){
            if(!j["bags_per_unit"].is_number()) { res.error(400, "bags_per_unit must be a number"); return; }
            bags = j["bags_per_unit"].get<double>();
            if(!(bags > 0 && bags <= 1000)) { res.error(400, "bags_per_unit must be in (0, 1000]"); return; }
        }
        auto conn = pool.acquire(); pqxx::work tx(*conn);
        auto r = tx.exec("INSERT INTO rcc_types (name, size) VALUES ($1, NULLIF($2,'')) RETURNING id", pqxx::params{name, size});
        int id = r[0][0].as<int>();
        if(hasBags) tx.exec("INSERT INTO rcc_type_cement (rcc_type_id, bags_per_unit, note, created_by) VALUES ($1,$2,'initial factor',$3)",pqxx::params{id, bags, req.user_id});
        audit(tx, "rcc_types", id, "RCC_TYPE_CREATED", req.user_id, j);
        tx.commit();
        res.json(201, {{"id", id}});
    }));

    app.put("/rcc-types/:id", requireAdmin(pool, [&pool](Request& req, Response& res){
        int id; if(!idParam(req, res, "id", id)) return;
        nlohmann::json j;
        if(!jsonBody(req, res, j)) return;
        auto conn = pool.acquire(); pqxx::work tx(*conn);
        auto cur = tx.exec("SELECT name, size, is_active FROM rcc_types WHERE id=$1 FOR UPDATE", pqxx::params{id});
        if(cur.empty()) { res.error(404, "RCC type not found"); return; }

        std::string name = j.contains("name") ? j["name"].get<std::string>() : cur[0]["name"].as<std::string>();
        std::string size = j.contains("size") ? j["size"].get<std::string>() : (cur[0]["size"].is_null() ? "" : cur[0]["size"].as<std::string>());
        bool active = j.contains("is_active") ? j["is_active"].get<bool>() : cur[0]["is_active"].as<bool>();
        if(name.empty() || name.size() > 100) { res.error(400, "name required (max 100 chars)"); return; }
        if(size.size() > 100) { res.error(400, "size max 100 chars"); return; }

        if(!active){
            auto bal = tx.exec("SELECT COALESCE(SUM(balance),0) AS b FROM current_rcc_stock WHERE rcc_type_id=$1", pqxx::params{id});
            if(bal[0]["b"].as<double>() != 0) { res.error(400, "units of this type are still in stock, cannot switch it off"); return; }
        }
        tx.exec("UPDATE rcc_types SET name=$2, size=NULLIF($3,''), is_active=$4 WHERE id=$1", pqxx::params{id, name, size, active});
        audit(tx, "rcc_types", id, "RCC_TYPE_UPDATED", req.user_id, j);
        tx.commit();
        res.json(200, {{"ok", true}});
    }));

    app.post("/rcc-types/:id/cement", requireAdmin(pool, [&pool](Request& req, Response& res){
        int id; if (!idParam(req, res, "id", id)) return;
        nlohmann::json j;
        if (!jsonBody(req, res, j)) return;
        if (!j.contains("bags_per_unit") || !j["bags_per_unit"].is_number()) {
            res.error(400, "bags_per_unit must be a number"); return;
        }
        double bags = j["bags_per_unit"].get<double>();
        if (!(bags > 0 && bags <= 1000)) {
            res.error(400, "bags_per_unit must be in (0, 1000]"); return;
        }
        std::string ef = j.value("effective_from", "");
        if(!ef.empty() && !isIsoDate(ef)) {
            res.error(400, "effective_from must be YYYY-MM-DD"); return;
        }
        std::string note = j.value("note", "");

        auto conn = pool.acquire(); pqxx::work tx(*conn);
        auto r = tx.exec(
          "INSERT INTO rcc_type_cement "
          "  (rcc_type_id, bags_per_unit, effective_from, note, created_by) "
          "VALUES ($1, $2, COALESCE(NULLIF($3::text,'')::date, "
          "        (now() AT TIME ZONE 'Asia/Kolkata')::date), $4, $5) "
          "RETURNING id",
          pqxx::params{id, bags, ef, note, req.user_id});
        int bags_id = r[0][0].as<int>();
        audit(tx, "rcc_type_cement", bags_id, "CEMENT_FACTOR_SET", req.user_id,{{"rcc_type_id", id}, {"bags_per_unit", bags}, {"effective_from", ef}});
        tx.commit();
        res.json(201, {{"id", bags_id}});
    }));

    app.get("/rcc-types/:id/cement", requireAuth(pool, [&pool](Request& req, Response& res){
        int id; if (!idParam(req, res, "id", id)) return;
        auto conn = pool.acquire(); pqxx::work tx(*conn);
        auto x = tx.exec(
          "SELECT id, bags_per_unit, effective_from::text AS from_date, note, created_at::text AS at "
          "FROM rcc_type_cement WHERE rcc_type_id = $1 ORDER BY effective_from DESC, id DESC",
          pqxx::params{id});
        tx.commit();
        nlohmann::json arr = nlohmann::json::array();
        for (auto i : x) arr.push_back({
            {"id", i["id"].as<long long>()},{"bags_per_unit", i["bags_per_unit"].as<double>()},{"effective_from", i["from_date"].as<std::string>()},
            {"note", nullableText(i["note"])},{"created_at", i["at"].as<std::string>()}
        });
        res.json(200, arr);
    }));

    // production
    app.post("/rcc-production", requireAuth(pool, [&pool](Request& req, Response& res){
        nlohmann::json j;
        if(!jsonBody(req, res, j)) return;

        if(!j.contains("site_id") || !j.contains("rcc_type_id") ||
           !j.contains("quantity") || !j.contains("cement_material_id")) {
            res.error(400, "need site_id, rcc_type_id, quantity, cement_material_id"); return;
        }
        int site = j["site_id"].get<int>(), pt   = j["rcc_type_id"].get<int>(),cement = j["cement_material_id"].get<int>(),qty  = j["quantity"].get<int>();
        std::string note = j.value("note", "");
        std::string ref  = j.value("client_ref", "");

        if(qty<=0 || qty>1000000) { res.error(400, "quantity must be greater than zero"); return; }
        if(!ref.empty() && !isUuid(ref)) { res.error(400, "client_ref must be a UUID"); return; }

        auto conn = pool.acquire(); pqxx::work tx(*conn);
        if(!canAccessSite(tx, req, site)) { res.error(403, "no access to this site"); return; }
        setUser(tx, req.user_id);

        // same request sent twice (double tap): return the first result, save nothing new
        if(!ref.empty()){
            auto dup = tx.exec("SELECT id FROM rcc_production WHERE client_ref = $1::uuid", pqxx::params{ref});
            if(!dup.empty()){
                res.json(200, {{"id", dup[0][0].as<long long>()}, {"duplicate", true}});
                return;
            }
        }

        // RCC type must be active, cement must be an active material measured in Bags
        auto chk = tx.exec("SELECT (SELECT is_active FROM rcc_types WHERE id=$1) AS pt, "
          "(SELECT is_active AND upper(unit)='BAGS' FROM materials WHERE id=$2) AS w",pqxx::params{pt, cement});
        if(chk[0]["pt"].is_null() || !chk[0]["pt"].as<bool>() || chk[0]["w"].is_null()  || !chk[0]["w"].as<bool>()){
            res.error(400, "unknown or inactive rcc_type / cement material (cement must be in Bags)");
            return;
        }

        // today's cement factor for this RCC type
        auto bags_r = tx.exec("SELECT bags_for($1::int, (now() AT TIME ZONE 'Asia/Kolkata')::date) AS c", pqxx::params{pt});
        if(bags_r[0]["c"].is_null()){
            res.error(409, "no cement factor set for this RCC type; set one first"); return;
        }
        double bags_per  = bags_r[0]["c"].as<double>(), consumed = std::round(bags_per * qty * 1000.0) / 1000.0;

        // production record (keeps the factor that was used)
        pqxx::result pr;
        try {
            pr = tx.exec(
            "INSERT INTO rcc_production (site_id, rcc_type_id, quantity, bags_per_unit, bags_consumed, cement_material_id, note, client_ref, created_by) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7,NULLIF($8,'')::uuid,$9) RETURNING id",pqxx::params{site, pt, qty, bags_per, consumed, cement, note, ref, req.user_id});
        } catch (const pqxx::unique_violation&) {
            auto existing = tx.exec("SELECT id FROM rcc_production WHERE client_ref = $1::uuid",pqxx::params{ref});
            if(!existing.empty()){
                res.json(200,{{"duplicate", true}});
                return; 
            }
            throw;    
        }
        long long prod_id = pr[0][0].as<long long>();

        // 2) cement OUT (the database will refuse this if there is not enough cement)
        tx.exec(
          "INSERT INTO stock_txns (site_id, material_id, type, quantity, note, production_id, created_by) "
          "VALUES ($1,$2,'USAGE',$3,$4,$5,$6)",pqxx::params{site, cement, consumed, "RCC production #" + std::to_string(prod_id), prod_id, req.user_id});

        // 3) units IN
        tx.exec("INSERT INTO rcc_txns (site_id, rcc_type_id, type, quantity, note, production_id, created_by) VALUES ($1,$2,'PRODUCED',$3,$4,$5,$6)",pqxx::params{site, pt, qty, "RCC production #" + std::to_string(prod_id), prod_id, req.user_id});

        audit(tx, "rcc_production", prod_id, "RCC_PRODUCED", req.user_id,{{"site_id", site}, {"rcc_type_id", pt}, {"quantity", qty},{"bags_per_unit", bags_per}, {"bags_consumed", consumed}});
        tx.commit();
        res.json(201, {{"id", prod_id}, {"bags_consumed", consumed}});
    }));

    // rcc stock-in (bought finished units) 
    app.post("/rcc-stock-in", requireAuth(pool, [&pool](Request& req, Response& res){
        nlohmann::json j;
        if(!jsonBody(req, res, j)) return;
        if(!j.contains("site_id") || !j.contains("rcc_type_id") || !j.contains("quantity")) {
            res.error(400, "need site_id, rcc_type_id, quantity"); return;
        }
        int site = j["site_id"].get<int>(),pt= j["rcc_type_id"].get<int>(),qty  = j["quantity"].get<int>();
        std::string party = j.value("party", "");
        std::string note  = j.value("note", ""), ref   = j.value("client_ref", "");
        if(qty<=0) { res.error(400, "quantity must be > 0"); return; }
        if(!ref.empty() && !isUuid(ref)) { res.error(400, "client_ref must be a UUID"); return; }

        auto conn = pool.acquire(); pqxx::work tx(*conn);
        if(!canAccessSite(tx, req, site)) { res.error(403, "no access to this site"); return; }

        auto chk = tx.exec("SELECT (SELECT is_active FROM rcc_types WHERE id=$1) AS pt, (SELECT is_active FROM sites WHERE id=$2) AS s",pqxx::params{pt, site});
        if (chk[0]["pt"].is_null() || !chk[0]["pt"].as<bool>() || chk[0]["s"].is_null()  || !chk[0]["s"].as<bool>()) {
            res.error(400, "unknown or inactive rcc_type / site"); return;
        }

        auto r = tx.exec(
          "INSERT INTO rcc_txns (site_id, rcc_type_id, type, quantity, party, note, client_ref, created_by) VALUES ($1,$2,'IN',$3,$4,$5,NULLIF($6,'')::uuid,$7) RETURNING id",pqxx::params{site, pt, qty, party, note, ref, req.user_id});
        audit(tx, "rcc_txns", r[0][0].as<long long>(), "RCC_STOCK_IN",req.user_id, j);
        tx.commit();
        res.json(201, {{"id", r[0][0].as<long long>()}});
    }));

    // rcc issue / sale 
    app.post("/rcc-usage", requireAuth(pool, [&pool](Request& req, Response& res){
        nlohmann::json j;
        if(!jsonBody(req, res, j)) return;
        if(!j.contains("site_id") || !j.contains("rcc_type_id") || !j.contains("quantity")) {
            res.error(400, "need site_id, rcc_type_id, quantity"); return;
        }
        int site = j["site_id"].get<int>();
        int pt   = j["rcc_type_id"].get<int>(),qty  = j["quantity"].get<int>();
        std::string party = j.value("party", "");
        std::string note  = j.value("note", "");
        std::string ref   = j.value("client_ref", "");
        if(qty <= 0) { res.error(400, "quantity must be > 0"); return; }
        if(!ref.empty() && !isUuid(ref)) { res.error(400, "client_ref must be a UUID"); return; }

        auto conn = pool.acquire(); pqxx::work tx(*conn);
        if(!canAccessSite(tx, req, site)) { res.error(403, "no access to this site"); return; }

        auto r = tx.exec(
          "INSERT INTO rcc_txns "
          "  (site_id, rcc_type_id, type, quantity, party, note, client_ref, created_by) VALUES ($1,$2,'OUT',$3,$4,$5,NULLIF($6,'')::uuid,$7) RETURNING id",
          pqxx::params{site, pt, qty, party, note, ref, req.user_id});
        audit(tx, "rcc_txns", r[0][0].as<long long>(), "RCC_USED",req.user_id, j);
        tx.commit();
        res.json(201, {{"id", r[0][0].as<long long>()}});
    }));

    // current rcc stock, one site 
    app.get("/sites/:id/rcc", requireAdmin(pool, [&pool](Request& req, Response& res){
        int id; if (!idParam(req, res, "id", id)) return;
        auto conn = pool.acquire(); pqxx::work tx(*conn);
        if (!canAccessSite(tx, req, id)) { res.error(403, "no access to this site"); return; }
        auto x = tx.exec(
          "SELECT rcc_type_id, rcc_type, balance FROM rcc_overview "
          "WHERE site_id = $1 ORDER BY rcc_type", pqxx::params{id});
        tx.commit();
        nlohmann::json arr = nlohmann::json::array();
        for (auto i : x) arr.push_back({
            {"rcc_type_id", i["rcc_type_id"].as<int>()},{"name", i["rcc_type"].as<std::string>()},{"balance",i["balance"].as<int>()}
        });
        res.json(200, arr);
    }));

    // production history, one site 
    app.get("/sites/:id/rcc-production", requireAuth(pool, [&pool](Request& req, Response& res){
        int id; if (!idParam(req, res, "id", id)) return;
        std::string from=req.query.count("from") && !req.query["from"].empty()?req.query["from"]:"2025-01-01";
        std::string to=req.query.count("to") && !req.query["to"].empty() ? req.query["to"]:"9999-12-31";
        auto conn = pool.acquire(); pqxx::work tx(*conn);
        if(!canAccessSite(tx, req, id)) { res.error(403, "no access to this site"); return; }
        auto x = tx.exec(
          "SELECT pp.id, pt.name AS rcc_type, pp.quantity, pp.bags_per_unit, "
          "       pp.bags_consumed, m.name AS cement, pp.txn_date::text AS date, pp.note, u.name AS by_name, "
          "       EXISTS(SELECT 1 FROM rcc_production_reversals r WHERE r.production_id = pp.id) AS reversed "
          "FROM rcc_production pp JOIN rcc_types pt ON pt.id = pp.rcc_type_id "
          "JOIN materials m ON m.id  = pp.cement_material_id JOIN users u ON u.id  = pp.created_by "
          "WHERE pp.site_id=$1 AND pp.txn_date >= $2::date AND pp.txn_date <= $3::date "
          "ORDER BY pp.created_at DESC, pp.id DESC LIMIT 200",pqxx::params{id, from, to});
        tx.commit();
        nlohmann::json arr = nlohmann::json::array();
        for (auto i : x) arr.push_back({
            {"id", i["id"].as<long long>()},{"rcc_type", i["rcc_type"].as<std::string>()},{"quantity", i["quantity"].as<int>()}, {"bags_per_unit", i["bags_per_unit"].as<double>()},
            {"bags_consumed", i["bags_consumed"].as<double>()}, {"cement", i["cement"].as<std::string>()},{"date", i["date"].as<std::string>()},
            {"note", nullableText(i["note"])},{"by", i["by_name"].as<std::string>()},{"reversed", i["reversed"].as<bool>()}
        });
        res.json(200, arr);
    }));

    // admin overview: rcc stock at every site 
    app.get("/admin/rcc-overview", requireAdmin(pool, [&pool](Request&, Response& res){
        auto conn = pool.acquire(); pqxx::work tx(*conn);
        auto x = tx.exec("SELECT site_id, site, rcc_type_id, rcc_type, balance FROM rcc_overview ORDER BY site_id, rcc_type");
        tx.commit();
        nlohmann::json arr = nlohmann::json::array();
        for (auto i : x) arr.push_back({
            {"site_id", i["site_id"].as<int>()}, {"site", i["site"].as<std::string>()},{"rcc_type_id", i["rcc_type_id"].as<int>()},
            {"rcc_type", i["rcc_type"].as<std::string>()},{"balance", i["balance"].as<int>()}
        });
        res.json(200, arr);
    }));


        // ---------- rcc entry history (shows which entries can still be edited) ----------
    app.get("/sites/:id/rcc-txns", requireAuth(pool, [&pool](Request& req, Response& res){
        int id; if(!idParam(req,res,"id",id)) return;
        std::string from = req.query.count("from") && !req.query["from"].empty() ? req.query["from"] : "1900-01-01";
        std::string to   = req.query.count("to")   && !req.query["to"].empty()   ? req.query["to"]   : "9999-12-31";
        int limit = 200;
        if(req.query.count("limit")){ try{ limit = std::stoi(req.query["limit"]); }catch(...){} }
        if(limit<1) limit=1;
        if(limit>500) limit=500;
        auto conn=pool.acquire(); pqxx::work tx(*conn);
        if(!canAccessSite(tx,req,id)){ res.error(403,"no access to this site"); return; }
        auto x=tx.exec(
          "SELECT t.id, pt.name AS rcc_type, t.type, t.quantity, t.party, t.note, t.txn_date::text AS date, "
          "u.name AS by_name, t.created_by, t.created_at::text AS created_at, "
          "(t.production_id IS NULL AND t.type IN ('IN','OUT') AND now() - t.created_at <= edit_window()) AS can_edit "
          "FROM rcc_txns t JOIN rcc_types pt ON pt.id=t.rcc_type_id JOIN users u ON u.id=t.created_by "
          "WHERE t.site_id=$1 AND t.txn_date >= $2::date AND t.txn_date <= $3::date "
          "ORDER BY t.created_at DESC, t.id DESC LIMIT $4", pqxx::params{id,from,to,limit});
        tx.commit();
        nlohmann::json arr=nlohmann::json::array();
        for(auto i:x){
            bool mine = i["created_by"].as<int>()==req.user_id;
            arr.push_back({{"id",i["id"].as<long long>()},{"rcc_type",i["rcc_type"].as<std::string>()},
                {"type",i["type"].as<std::string>()},{"quantity",i["quantity"].as<int>()},
                {"party",nullableText(i["party"])},{"note",nullableText(i["note"])},{"date",i["date"].as<std::string>()},
                {"by",i["by_name"].as<std::string>()},{"created_at",i["created_at"].as<std::string>()},
                {"editable", mine && i["can_edit"].as<bool>()}});
        }
        res.json(200,arr);
    }));

    // edit / delete a bought or issued rcc entry 
    app.put("/rcc-txns/:id", requireAuth(pool, [&pool](Request& req, Response& res){
        int id; if(!idParam(req,res,"id",id)) return;
        nlohmann::json j; if(!jsonBody(req,res,j)) return;
        auto conn=pool.acquire(); pqxx::work tx(*conn);
        setUser(tx,req.user_id);
        auto cur=tx.exec("SELECT quantity, note, party FROM rcc_txns WHERE id=$1",pqxx::params{id});
        if(cur.empty()){ res.error(404,"entry not found"); return; }
        int qty = j.contains("quantity") ? j["quantity"].get<int>() : cur[0]["quantity"].as<int>();
        std::string note  = j.contains("note")  ? j["note"].get<std::string>()  : (cur[0]["note"].is_null()  ? "" : cur[0]["note"].as<std::string>());
        std::string party = j.contains("party") ? j["party"].get<std::string>() : (cur[0]["party"].is_null() ? "" : cur[0]["party"].as<std::string>());
        if(qty<=0 || qty>1000000){ res.error(400,"quantity must be 1..1000000"); return; }
        tx.exec("UPDATE rcc_txns SET quantity=$2, note=$3, party=$4 WHERE id=$1",pqxx::params{id,qty,note,party});
        tx.commit();
        res.json(200,{{"ok",true}});
    }));

    app.del("/rcc-txns/:id", requireAuth(pool, [&pool](Request& req, Response& res){
        int id; if(!idParam(req,res,"id",id)) return;
        auto conn=pool.acquire(); pqxx::work tx(*conn);
        setUser(tx,req.user_id);
        auto r=tx.exec("DELETE FROM rcc_txns WHERE id=$1 RETURNING id",pqxx::params{id});
        if(r.empty()){ res.error(404,"entry not found"); return; }
        tx.commit();
        res.json(200,{{"ok",true}});
    }));

    // admin: correct rcc stock (adds a NEW row, never edits history) 
    app.post("/admin/rcc-adjustments", requireAdmin(pool, [&pool](Request& req, Response& res){
        nlohmann::json j; if(!jsonBody(req,res,j)) return;
        int site=j.value("site_id",0), pt=j.value("rcc_type_id",0), qty=j.value("quantity",0);
        std::string dir=j.value("direction",""), reason=j.value("reason","");
        if(site<=0||pt<=0||qty<=0||qty>1000000){ res.error(400,"need site_id, rcc_type_id, quantity (1..1000000)"); return; }
        if(dir!="PLUS" && dir!="MINUS"){ res.error(400,"direction must be PLUS or MINUS"); return; }
        if(reason.size()<5 || reason.size()>300){ res.error(400,"reason is required (5-300 characters)"); return; }
        auto conn=pool.acquire(); pqxx::work tx(*conn);
        setUser(tx,req.user_id);
        auto r=tx.exec("INSERT INTO rcc_txns (site_id,rcc_type_id,type,quantity,note,created_by) VALUES ($1,$2,$3,$4,$5,$6) RETURNING id",
                       pqxx::params{site,pt,std::string("ADJUST_")+dir,qty,"Correction: "+reason,req.user_id});
        audit(tx,"rcc_txns",r[0][0].as<long long>(),"RCC_ADJUSTMENT",req.user_id,j);
        tx.commit();
        res.json(201,{{"id",r[0][0].as<long long>()}});
    }));

    //  admin: undo a whole production run (units out, cement back in), once 
    app.post("/admin/rcc-production/:id/reverse", requireAdmin(pool, [&pool](Request& req, Response& res){
        int id; if(!idParam(req,res,"id",id)) return;
        nlohmann::json j; if(!jsonBody(req,res,j)) return;
        std::string reason=j.value("reason","");
        if(reason.size()<5 || reason.size()>300){ res.error(400,"reason is required (5-300 characters)"); return; }
        auto conn=pool.acquire(); pqxx::work tx(*conn);
        setUser(tx,req.user_id);
        auto pr=tx.exec("SELECT site_id, rcc_type_id, quantity, cement_material_id, bags_consumed "
                        "FROM rcc_production WHERE id=$1 FOR SHARE",pqxx::params{id});
        if(pr.empty()){ res.error(404,"production entry not found"); return; }
        auto done=tx.exec("SELECT 1 FROM rcc_production_reversals WHERE production_id=$1",pqxx::params{id});
        if(!done.empty()){ res.error(409,"this production was already reversed"); return; }
        tx.exec("INSERT INTO rcc_production_reversals (production_id, reversed_by, reason) VALUES ($1,$2,$3)",pqxx::params{id,req.user_id,reason});
        std::string note="Reversal of RCC production #"+std::to_string(id)+": "+reason;
        // units leave stock (the database refuses this if they were already sold)
        tx.exec("INSERT INTO rcc_txns (site_id,rcc_type_id,type,quantity,note,production_id,created_by) VALUES ($1,$2,'ADJUST_MINUS',$3,$4,$5,$6)",
                pqxx::params{pr[0]["site_id"].as<int>(),pr[0]["rcc_type_id"].as<int>(),pr[0]["quantity"].as<int>(),note,id,req.user_id});
        // cement comes back
        tx.exec("INSERT INTO stock_txns (site_id,material_id,type,quantity,note,production_id,created_by) VALUES ($1,$2,'ADMIN_PLUS',$3,$4,$5,$6)",
                pqxx::params{pr[0]["site_id"].as<int>(),pr[0]["cement_material_id"].as<int>(),pr[0]["bags_consumed"].as<double>(),note,id,req.user_id});
        audit(tx,"rcc_production",id,"RCC_PRODUCTION_REVERSED",req.user_id,j);
        tx.commit();
        res.json(200,{{"ok",true}});
    }));

    //  admin: "how much cement do I need for this plan?"  /admin/cement-plan?site_id=1&plan=1:500,2:300 
    app.get("/admin/cement-plan", requireAdmin(pool, [&pool](Request& req, Response& res){
        int site=0;
        try{ site=std::stoi(req.query.count("site_id")?req.query["site_id"]:"0"); }catch(...){}
        std::string plan=req.query.count("plan")?req.query["plan"]:"";
        if(site<=0||plan.empty()){ res.error(400,"need site_id and plan=typeId:count,typeId:count"); return; }
        std::vector<std::pair<int,int>> items;
        { std::stringstream ss(plan); std::string part;
          while(std::getline(ss,part,',')){
              auto c=part.find(':');
              if(c==std::string::npos || items.size()>=50){ res.error(400,"bad plan format"); return; }
              try{ int t=std::stoi(part.substr(0,c)), q=std::stoi(part.substr(c+1));
                   if(t<=0||q<=0||q>1000000){ throw 1; }
                   items.push_back({t,q}); }
              catch(...){ res.error(400,"bad plan format"); return; }
          } }
        auto conn=pool.acquire(); pqxx::work tx(*conn);
        nlohmann::json arr=nlohmann::json::array(); double need=0; bool missing=false;
        for(auto &it:items){
            auto r=tx.exec("SELECT name, bags_for(id,(now() AT TIME ZONE 'Asia/Kolkata')::date) AS c FROM rcc_types WHERE id=$1 AND is_active",pqxx::params{it.first});
            if(r.empty()){ res.error(400,"unknown RCC type "+std::to_string(it.first)); return; }
            if(r[0]["c"].is_null()){ missing=true; arr.push_back({{"rcc_type_id",it.first},{"name",r[0]["name"].as<std::string>()},{"units",it.second},{"bags_per_unit",nullptr},{"bags_needed",nullptr}}); continue; }
            double f=r[0]["c"].as<double>(), n=std::round(f*it.second*1000.0)/1000.0; need+=n;
            arr.push_back({{"rcc_type_id",it.first},{"name",r[0]["name"].as<std::string>()},{"units",it.second},{"bags_per_unit",f},{"bags_needed",n}});
        }
        auto b=tx.exec("SELECT COALESCE(SUM(cs.balance),0) AS b FROM current_stock cs JOIN materials m ON m.id=cs.material_id "
                       "WHERE cs.site_id=$1 AND upper(m.unit)='BAGS'",pqxx::params{site});
        tx.commit();
        double bal=b[0]["b"].as<double>();
        res.json(200,{{"items",arr},{"total_bags_needed",need},{"cement_balance_bags",bal},
                      {"shortfall_bags",need>bal?need-bal:0.0},{"missing_factor",missing}});
    }));

    //  admin: rcc report  /admin/rcc-report?from=2026-10-01&to=2026-10-31&site_id=0 
    app.get("/admin/rcc-report", requireAdmin(pool, [&pool](Request& req, Response& res){
        std::string from=req.query.count("from")&&!req.query["from"].empty()?req.query["from"]:"1900-01-01";
        std::string to  =req.query.count("to")&&!req.query["to"].empty()?req.query["to"]:"9999-12-31";
        int site=0; try{ site=std::stoi(req.query.count("site_id")?req.query["site_id"]:"0"); }catch(...){}
        auto conn=pool.acquire(); pqxx::work tx(*conn);
        auto x=tx.exec(
          "SELECT s.name AS site, p.name AS rcc_type, COALESCE(SUM(CASE WHEN t.txn_date < $1::date THEN rcc_sign(t.type)*t.quantity END),0) AS opening, "
          " COALESCE(SUM(CASE WHEN t.txn_date BETWEEN $1::date AND $2::date AND t.type='PRODUCED' THEN t.quantity END),0) AS produced, "
          " COALESCE(SUM(CASE WHEN t.txn_date BETWEEN $1::date AND $2::date AND t.type='IN' THEN t.quantity END),0) AS bought, COALESCE(SUM(CASE WHEN t.txn_date BETWEEN $1::date AND $2::date AND t.type='OUT' THEN t.quantity END),0) AS issued, "
          " COALESCE(SUM(CASE WHEN t.txn_date BETWEEN $1::date AND $2::date AND t.type IN ('ADJUST_PLUS','ADJUST_MINUS') THEN rcc_sign(t.type)*t.quantity END),0) AS adjusted, "
          " COALESCE(SUM(CASE WHEN t.txn_date <= $2::date THEN rcc_sign(t.type)*t.quantity END),0) AS closing "
          "FROM rcc_txns t JOIN sites s ON s.id=t.site_id JOIN rcc_types p ON p.id=t.rcc_type_id "
          "WHERE ($3 = 0 OR t.site_id=$3) GROUP BY s.name, p.name ORDER BY s.name, p.name",pqxx::params{from,to,site});
        auto w=tx.exec(
          "SELECT s.name AS site, COALESCE(SUM(pp.bags_consumed),0) AS bags FROM rcc_production pp JOIN sites s ON s.id=pp.site_id "
          "WHERE pp.txn_date BETWEEN $1::date AND $2::date AND ($3 = 0 OR pp.site_id=$3) "
          "AND NOT EXISTS (SELECT 1 FROM rcc_production_reversals r WHERE r.production_id=pp.id) GROUP BY s.name ORDER BY s.name",
          pqxx::params{from,to,site});
        tx.commit();
        nlohmann::json rows=nlohmann::json::array(), cement=nlohmann::json::array();
        for(auto i:x) rows.push_back({{"site",i["site"].as<std::string>()},{"rcc_type",i["rcc_type"].as<std::string>()},
            {"opening",i["opening"].as<int>()},{"produced",i["produced"].as<int>()},{"bought",i["bought"].as<int>()},
            {"issued",i["issued"].as<int>()},{"adjusted",i["adjusted"].as<int>()},{"closing",i["closing"].as<int>()}});
        for(auto i:w) cement.push_back({{"site",i["site"].as<std::string>()},{"cement_used_bags",i["bags"].as<double>()}});
        res.json(200,{{"units",rows},{"cement_used",cement}});
    }));

}