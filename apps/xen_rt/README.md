# Apollo Xen 실시간 게스트

`zephyr-apollo-domu`는 AP의 비권한 AArch64 게스트다. Xen이 vCPU0을 pCPU3에 고정하며 Zephyr는 `xenvm//gicv3`의 guest IPA `0x40000000`에서 실행한다. 부트로더가 Xen에 넘기는 파일은 Arm64 Image 헤더를 가진 `zephyr-apollo-domu.bin`이다. 물리 UART가 없는 플랫폼에서는 `zephyr-apollo-domu-timer.bin`을 사용한다.

## 타이머와 UART

주기 태스크는 20 ms마다 절대 tick에 맞춰 깨어나 가상 카운터의 인접 샘플 간격과 목표 주기의 차이를 계산한다. 100개 샘플마다 별도 스레드가 절대 간격 오차의 p99와 최댓값, 한 주기 이상 늦어 건너뛴 release 수를 출력한다. `window` 번호로 출력 누락을 식별하고 DomC가 읽은 vCPU hard affinity로 물리 CPU를 확인한다. QVP에서의 지터는 모델과 콘솔 부하에 영향을 받는다. DomU는 윈도가 끝나면 XenStore의 자기 `data/apollo/ready`에 `domid=<id> window=<n> rng=<완료 수> block=<완료 수> pv_dropped=<누적 바이트 수>`를 기록한다. DomC는 재생성 후에도 이 값이 증가하는지 읽을 수 있다.

QVP 이미지에는 UART2의 PIO guest IPA `0x34000000`, 크기 64 KiB, SPI 332(INTID 364), 24 MHz, 32-bit MMIO가 필요하다. NS16550 드라이버로 MCR 내부 loopback을 켜고 TX IRQ에서 8바이트를 제출한다. RX IRQ에서 같은 순서로 모두 읽으면 `uart2_loopback`이 나온다. 초기 DomU는 Xen의 `console_io`와 `guest_loglvl=all`로 로그를 출력한다. DomC가 다시 생성한 DomU는 같은 바이너리로 `HVM_PARAM_CONSOLE_PFN`과 `HVM_PARAM_CONSOLE_EVTCHN`을 읽어 PV 콘솔 링을 사용한다. DomC가 이 링을 UART에 전달하면 `APOLLO_DOMC guest_console domid=<id> APOLLO_DOMU ready ... console=pv-ring`이 보인다. 링이 가득 차면 게스트는 전송하지 못한 바이트 수를 XenStore `data/apollo/ready`의 `pv_dropped`에 누적하고 실시간 태스크를 계속 실행한다.

## VirtIO와 수명주기

| 장치 | 게스트 MMIO | 가상 INTID | 한 요청의 검증 |
|---|---|---|---|
| RNG | `0x02000000` | 33 | 32바이트를 쓰는 descriptor 하나. used 길이와 IRQ를 확인하고 수신 CRC32를 기록한다. |
| 읽기 전용 블록 | `0x02000200` | 34 | `VIRTIO_BLK_F_RO`를 협상하고 sector 0의 512바이트 전부를 `(i + 0x31) & 0xff`와 대조한다. |

각 장치는 MMIO v2, `VERSION_1`, `ACCESS_PLATFORM`, 크기 8인 split queue 0을 사용한다. DMA 주소는 bit 63과 Xen grant reference를 페이지 단위로 결합한다. descriptor·avail·블록 요청 헤더에는 읽기 권한을, used·응답 버퍼에는 쓰기 권한을 준다. 첫 완료 때 `grant_flags`로 Xen이 설정한 매핑 상태를 기록한다. 게스트는 XenStore에 예약된 grant를 보존하고 자신의 v1 grant 프레임 내 전용 범위만 관리한다.

FE는 XenStore의 `device/virtio/{0,1}/backend`와 `backend-id`, 양쪽 backend의 `state`, DomD의 `apollo/virtio/{frontend-id,generation,ready,quiesce}`를 한 트랜잭션에서 읽는다. 실제 DomU ID와 부팅 세대, 두 장치의 준비 상태가 일치할 때 MMIO를 처음 접근한다. `virtio_complete`는 실제 vIRQ와 used ring, 데이터 검증을 모두 통과해야 출력한다.

정상 종료 시 DomC가 해당 세대의 `quiesce`를 게시하고 DomD가 두 장치를 state 5로 변경한다. DomD가 IOREQ를 계속 처리하는 동안 FE는 IRQ를 마스크하고 device status를 0으로 재설정한다. QEMU가 이미 종료된 세대는 DomD가 두 장치를 state 6으로 표시한다. FE는 이때 MMIO 접근 없이 Xen의 grant 상태를 점검한다. 모든 사용 중 플래그가 해제되면 grant를 회수하고 `device/virtio/{0,1}/quiesced`로 응답한다. DomU 자체 종료 때는 UART2 worker를 깨워 종료를 확인하고 가상 IRQ와 UART IER를 마스킹한다. RX FIFO를 비우고 TX가 완전히 비면 MCR의 정상 모드와 IER=0을 확인해 `uart2_quiesced`를 기록한다. DomD 재시작 중에는 UART2 worker가 계속 동작한다. DomU의 `control/shutdown` 요청은 `poweroff`와 `reboot`를 지원하며 정리 후 요청을 비우고 `SCHEDOP_shutdown`을 호출한다.

갑작스러운 BE 장애 시 미완료 grant 페이지는 회수 가능할 때까지 재사용을 보류한다. 큐 완료 대기 한도는 500 ms다. 이미 Xen에 전달된 동기 MMIO IOREQ가 막히면 단일 vCPU의 게스트 타이머만으로 해당 접근을 중단할 수 없으므로 이 상황의 복구와 실시간성은 하이퍼바이저에서 검증한다.
