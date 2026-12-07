L4Route - Load Testing Script
==========================================

USAGE:
------
python load_test_advanced.py [OPTIONS]

OPTIONS:
--------
--host HOST          Gateway host (default: 127.0.0.1)
--port PORT          Gateway port (default: 9001)
--protocol PROTOCOL  Protocol: tcp or udp (default: tcp)
--clients NUM        Number of concurrent clients (default: 100)
--duration SECS      Test duration in seconds (default: 60)
--ramp-up SECS       Ramp-up time in seconds (default: 10)

EXAMPLES:
---------

1. Basic TCP load test with 100 clients for 60 seconds:
   python load_test_advanced.py --host 127.0.0.1 --port 9001 --protocol tcp

2. UDP load test with 50 clients:
   python load_test_advanced.py --host 127.0.0.1 --port 9002 --protocol udp --clients 50

3. Heavy load test with 500 clients for 5 minutes:
   python load_test_advanced.py --clients 500 --duration 300

4. Quick stress test with fast ramp-up:
   python load_test_advanced.py --clients 1000 --duration 120 --ramp-up 5

OUTPUT:
-------
- Real-time progress bar showing active connections and requests/sec
- Final statistics including success rate, response times, and throughput
- JSON file with detailed metrics and timeline data

VIEWING RESULTS:
----------------
- Results are exported to: loadtest_tcp_TIMESTAMP.json or loadtest_udp_TIMESTAMP.json
- The dashboard at http://localhost:9090 shows real-time traffic graph
- Use the graph to visualize connection patterns during load tests

TIPS:
-----
- Start with lower client counts (50-100) to baseline performance
- Increase gradually to find capacity limits
- Monitor the dashboard graph during tests
- Check gateway logs for any errors or warnings
- Use ramp-up to avoid thundering herd at test start
