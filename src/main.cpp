#include <cstdlib>
#include <iostream>

#include "auth/password.hpp"
#include "db/Pool.hpp"
#include "handlers/admin.hpp"
#include "handlers/authorization.hpp"
#include "handlers/stock.hpp"
#include "http/App.hpp"
#include "handlers/reports.hpp"
#include "handlers/rcc.hpp"
#include "handlers/casting.hpp"
#include "handlers/receipts.hpp"
#include "handlers/attendance.hpp"

int main(int argc, char** argv) {
    pw::init();

    if(argc == 3 && std::string(argv[1]) == "hashpw"){
        std::cout << pw::hash(argv[2]) << "\n";
        return 0;
    }

    const char* url = std::getenv("DATABASE_URL");
    if (!url) { std::cerr << "DATABASE_URL not set\n"; return 1; }
    try { jwtSecret(); }
    catch (const std::exception& e) { std::cerr << e.what() << "\n"; return 1; }
    const char* p = std::getenv("PORT");
    int port = p ? std::atoi(p) : 8080;

    Pool pool(url,8);
    App app;

    app.get("/health", [](Request&, Response& res) { res.json(200, {{"ok", true}}); });

    registerAuthRoutes(app, pool);
    registerReportRoutes(app, pool);
    registerStockRoutes(app, pool);
    registerAdminRoutes(app, pool);
    registerRccRoutes(app, pool);
    registerCastingRoutes(app, pool);
    registerReceiptRoutes(app, pool);
    registerAttendanceRoutes(app, pool);
    app.listen(port);
}