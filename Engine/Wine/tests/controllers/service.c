// SPDX-License-Identifier: GPL-3.0-only
/* Ready's real controller service with a simulated pad, for the end-to-end test.
 *
 * R=../../../../Sources/ReadyInput
 * cc -O2 -I$R/include service.c $R/(every .c) -framework IOKit -framework CoreFoundation -lobjc -o service
 * service shm:/name identity SPEC [SOCKET]     identity as in ready_input_protocol.h; SOCKET serves the Linux Wine
 *
 * Prints every change of the output the pad receives. "quit" on standard input ends it.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ready_input_simulator.h"
#include "ready_input_socket.h"

static ready_input_simulator *simulator;

static void *watch(void *arg)
{
    ready_simulated_output last = {0}, now;
    (void)arg;
    for (;; usleep(5000)) {
        if (!ready_input_simulator_output(simulator, 0, &now) || now.reports == last.reports) continue;
        last = now;
        printf("output %u size %zu corrupt %u motors %04x,%04x rgb %02x%02x%02x bytes", now.reports, now.size, now.corrupt,
               now.feedback.low_motor, now.feedback.high_motor, now.feedback.red, now.feedback.green, now.feedback.blue);
        for (size_t i = 0; i < now.size && i < 48; i++) printf(" %02x", now.bytes[i]);
        printf("\n");
        fflush(stdout);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    char line[16];
    pthread_t thread;
    uint64_t id = 0;
    if (argc != 4 && argc != 5) return 64;
    ready_input_service *service = ready_input_service_start_isolated(argv[1], NULL, NULL);
    if (!service) { perror("service"); return 1; }
    if (argc == 5) unlink(argv[4]);
    if (argc == 5 && !ready_input_socket_start(ready_input_service_bus(service), argv[4])) { perror("socket"); return 1; }
    ready_input_service_set_interface(service, false);
    if (!(simulator = ready_input_simulator_start(service, argv[3]))) { perror("simulator"); return 1; }
    for (int i = 0; i < 200 && !(id = ready_input_simulator_controller(simulator, 0)); i++) usleep(10000);
    ready_controller_config config;
    ready_controller_config_default(&config);
    config.identity = atoi(argv[2]);
    ready_input_service_configure(service, id, &config);
    pthread_create(&thread, NULL, watch, NULL);
    printf("bus %s\n", ready_input_service_bus(service));
    fflush(stdout);
    while (fgets(line, sizeof(line), stdin) && strncmp(line, "quit", 4)) ;
    ready_controller_latency latency;
    ready_simulated_input input;
    ready_input_service_latency(service, id, &latency);
    ready_input_simulator_input(simulator, 0, &input);
    printf("sent %llu reports at %.0f Hz, process %.1f us, published->consumed average %.1f peak %.1f us\n",
           (unsigned long long)input.sent, latency.report_rate, latency.process_average, latency.consume_average, latency.consume_peak);
    fflush(stdout);
    _exit(0);
}
