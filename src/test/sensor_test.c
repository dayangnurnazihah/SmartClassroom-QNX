/* =====================================================================
 * SmartClassroom.c - Main Integration File
 * Member 2 (Actuator Lead) Integration
 * ===================================================================== */
#include "sensor_node.h"
#include "actuator_ctrl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/netmgr.h>

#define TOTAL_RELEASES 40

int main(int argc, char **argv) {
    RunMode mode = MODE_RESOLVED;
    int faults = 1;

    // Parse arguments
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--baseline"))      mode = MODE_BASELINE;
        else if (!strcmp(argv[i], "--resolved")) mode = MODE_RESOLVED;
        else if (!strcmp(argv[i], "--faults"))   faults = 1;
        else if (!strcmp(argv[i], "--normal"))   faults = 0;
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("SmartClassroom | Integration Mode: %s\n",
           mode == MODE_BASELINE ? "BASELINE" : "RESOLVED");

    // 1. Setup QNX Channels
    int chid = ChannelCreate(0);
    if (chid == -1) { perror("ChannelCreate"); return EXIT_FAILURE; }
    int coid = ConnectAttach(ND_LOCAL_NODE, 0, chid, _NTO_SIDE_CHANNEL, 0);

    int wd_chid = ChannelCreate(0);
    int wd_coid = ConnectAttach(ND_LOCAL_NODE, 0, wd_chid, _NTO_SIDE_CHANNEL, 0);

    // 2. Initialize Member 1's Sensor
    SensorNode sensor;
    int rc = sensor_init(&sensor, coid, TOTAL_RELEASES, faults);
    if (rc) { fprintf(stderr, "sensor_init: %s\n", strerror(rc)); return EXIT_FAILURE; }

    // 3. Initialize Member 2's Actuator
    ActuatorCtrl act;
    rc = actuator_init(&act, &sensor, mode, wd_chid, wd_coid);
    if (rc) { fprintf(stderr, "actuator_init: %s\n", strerror(rc)); return EXIT_FAILURE; }

    // 4. Start Threads
    pthread_t sensor_tid, actuator_tid, watchdog_tid;
    pthread_create(&watchdog_tid, NULL, watchdog_thread, &act);
    pthread_create(&actuator_tid, NULL, actuator_thread, &act);
    pthread_create(&sensor_tid,   NULL, sensor_thread,   &sensor);

    // 5. Wait for completion
    pthread_join(sensor_tid, NULL);
    pthread_join(actuator_tid, NULL);
    act.stop = 1;
    pthread_join(watchdog_tid, NULL);

    // 6. Print Reports
    sensor_print_summary(&sensor);
    actuator_print_summary(&act);

    // 7. Cleanup
    actuator_destroy(&act);
    sensor_destroy(&sensor);
    ConnectDetach(wd_coid); ChannelDestroy(wd_chid);
    ConnectDetach(coid);    ChannelDestroy(chid);

    return 0;
}
